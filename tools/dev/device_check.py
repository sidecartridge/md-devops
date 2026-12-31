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
  - the three debug channels, recorded for the whole run: the HTTP debug
    stream (debug.txt), the probe's UART console (console.txt) and the
    Multi-device's USB CDC (usbcdc.txt).

With the Debug Probe it also reads which machine the cartridge is in (the
_MCH cookie the ST publishes in shared variable 0); without it, give
--machine. Everything is written to tools/dev/logs/device/<time>-<machine>/
(report.json, the program reports, the three channels), and the exit code is the number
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
import hashlib
import json
import os
import re
import shlex
import socket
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


def swd(*argv: str) -> tuple[int, str]:
    out = subprocess.run([sys.executable, str(DEV / "swd.py"), *argv],
                         capture_output=True, text=True, timeout=120)
    return out.returncode, (out.stdout + out.stderr).strip()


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

    def start_channels(self):
        """The three debug channels, each to its own file for the whole run:
        the HTTP debug stream (debug.txt), the probe's UART console
        (console.txt) and the Multi-device's USB CDC (usbcdc.txt)."""
        import console
        self.http_channel = st_programs.DebugCapture(self.api, self.work / "debug.txt").start()
        self.serial = []
        if not self.args.no_serial:
            self.serial.append(st_programs.SerialCapture(
                "uart console", self.args.uart or console.find_probe_port(), 921600,
                self.work / "console.txt", held_log=Path(console.LOG_DEFAULT)).start())
            self.serial.append(st_programs.SerialCapture(
                "usb cdc", self.args.cdc or console.find_usb_port("Pico"), 115200,
                self.work / "usbcdc.txt").start())
        for cap in self.serial:
            print(f"  {cap.name}: {cap.status}")

    def stop_channels(self):
        time.sleep(1)
        self.http_channel.stop()
        for cap in self.serial:
            cap.stop()
        source = "/api/v1/debug/log"
        if self.http_channel.connections != 1:
            source += f" ({self.http_channel.connections} connections: lines sent between them are missing)"
        self.channels = [{"channel": "http debug stream", "source": source,
                          "file": "debug.txt", "bytes": self.http_channel.bytes}]
        self.channels += [cap.summary() for cap in self.serial]

    def run(self) -> int:
        try:
            ping = self.api.get("/api/v1/ping")
            health = self.api.get("/api/v1/system/health")
        except (OSError, RuntimeError) as err:
            print(f"the device does not answer at {self.args.host}: {err}")
            return 1
        # The machine and its TOS as the ST reported them at boot
        # (GET /api/v1/system/machine); a firmware without that endpoint
        # (404, v1.1.0) leaves it to the probe or --machine.
        status, self.machine_report = self.api.json("GET", "/api/v1/system/machine")
        if status != 200:
            self.machine_report = None
        reported = None
        if self.machine_report and self.machine_report.get("checked_in"):
            tos = self.machine_report.get("tos") or {}
            reported = (f"{self.machine_report.get('machine') or self.machine_report.get('mch')}"
                        f"-tos{tos.get('version', '').replace('.', '')}" if tos else
                        self.machine_report.get("machine"))
        machine = self.args.machine or reported or (
            None if self.args.no_swd else probe_machine())
        self.machine = machine or "unknown"
        self.build = health.get("build")
        self.work = DEV / "logs" / "device" / f"{time.strftime('%Y%m%d-%H%M%S')}-{self.machine}"
        self.work.mkdir(parents=True)
        print(f"device {self.args.host}: {ping.get('version')} build {self.build}"
              f" ({'debug' if health.get('debug') else 'release'}), machine {self.machine}"
              f"{'' if machine else ' (give --machine, or connect the probe)'}")
        if self.machine_report:
            if self.machine_report.get("checked_in"):
                tos = self.machine_report.get("tos") or {}
                print(f"the ST reported: {self.machine_report.get('machine')} "
                      f"(_MCH {self.machine_report.get('mch')}), TOS {tos.get('version', '?')} of "
                      f"{tos.get('date', '?')}, country {tos.get('country', '?')}, "
                      f"{'PAL' if tos.get('pal') else 'NTSC'}, {self.machine_report.get('ram_kb')} KB")
            else:
                print("the ST has not checked in since the device started: reset the ST first")
        print(f"report: {self.work.relative_to(ROOT)}")
        self.start_channels()
        try:
            return self.checks(health)
        finally:
            self.stop_channels()
            self.write_report()

    def checks(self, health: dict) -> int:
        if "transfer" in self.args.check:
            self.check_transfer()  # the card and the network only: no ST needed
        if "wifi" in self.args.check:
            self.check_wifi()
        if "sd-pull" in self.args.check:
            self.check_sd_pull()
        if not self.programs() and not {"locked", "soak", "cache", "reset-run"} & set(self.args.check):
            return self.finish()
        if self.machine_report and not self.machine_report.get("checked_in"):
            self.step("st checked in", "fail", "no boot report from the ST since the device "
                      "started (a flash, or the Multi-device alone restarted): reset the ST")
            return self.finish()
        runner = self.api.get("/api/v1/runner")
        if not runner.get("active"):
            self.step("runner", "fail", "the Runner is not active: start [U], or [G] "
                      "with the GEMDRIVE Runner")
        else:
            mode = "[G], DEVOPS.ACC" if runner.get("tsr") else "[U]"
            self.step("runner", "pass", mode)
            self.run_programs(health)
            if "locked" in self.args.check:
                self.check_locked()
            if "soak" in self.args.check:
                self.check_soak()
            if "cache" in self.args.check:
                self.check_cache()
            if "reset-run" in self.args.check:
                self.check_reset_run()
        return self.finish()

    def answers(self) -> bool:
        try:
            st_programs.Api(self.args.host, timeout=2).get("/api/v1/ping")
            return True
        except (OSError, RuntimeError):
            return False

    def wifi_counters(self) -> dict:
        health = self.api.get("/api/v1/system/health")
        return health.get("wifi") or {}

    def check_wifi(self):
        """--check wifi: the link supervisor brings the device back by itself,
        after the station leaves the network (DEVHOOKS_APP_WIFI_LEAVE) and
        after the gateway stops answering while the link looks perfect
        (DEVHOOKS_APP_WIFI_FAKE_GATEWAY, which only the 60 s gateway probe
        can notice). Debug builds, over the probe. Measures how long until
        the API answers again, with the health report's counters."""
        cases = (("leave the network", "wifi_leave", "rejoins", 120),
                 ("gateway unreachable", "wifi_fake_gateway", "unreachable", 300))
        for label, app, counter, limit in cases:
            before = self.wifi_counters()
            rc, out = swd("app", app)
            if rc != 0 or "result 1" not in out:
                self.step(f"wifi: {label}", "fail", f"swd.py app {app}: {out[-120:]}")
                continue
            started = time.time()
            down_at = None
            while time.time() - started < limit:
                if self.answers():
                    if down_at is not None or counter == "unreachable":
                        try:
                            after = self.wifi_counters()
                        except (OSError, RuntimeError):
                            after = {}
                        if after.get(counter, 0) > before.get(counter, 0) and after.get("link_up"):
                            break
                elif down_at is None:
                    down_at = time.time() - started
                time.sleep(1)
            else:
                self.step(f"wifi: {label}", "fail",
                          f"not back within {limit} s (down after "
                          f"{down_at if down_at is not None else '-'} s)")
                continue
            back = time.time() - started
            after = self.wifi_counters()
            self.step(f"wifi: {label}", "pass",
                      f"answering again after {back:.0f} s"
                      + (f" (silent for {back - down_at:.0f} s)" if down_at is not None else "")
                      + f"; {counter} {before.get(counter, 0)} -> {after.get(counter, 0)}, "
                      f"power_save {after.get('power_save')}")

    def say(self, text: str):
        print(f"\n>>> {text}", flush=True)

    def check_sd_pull(self):
        """--check sd-pull: one action from you, twice. While the card is
        read without pause, pull it: the first answer that is not 200 must
        be 503 no_sd_card at once (not 500 disk_error), and the card put back
        must be mounted again within seconds. With the Runner up, GDTEST then
        runs, to show GEMDRIVE serves from the card again."""
        def probe():
            try:
                status, reply = self.api.json("GET", "/api/v1/gemdrive/files?path=/")
                return status, reply.get("code", "")
            except (OSError, RuntimeError) as err:
                return 0, str(err)[:40]
        status, _ = probe()
        if status != 200:
            self.step("sd: card in", "fail", f"the card is not answering ({status})")
            return
        self.say("PULL THE SD CARD OUT NOW. Waiting for the device to notice...")
        seen, first, started = [], None, time.time()
        while time.time() - started < 600:
            status, code = probe()
            if status != 200:
                first = (status, code, time.time())
                seen.append(f"{status} {code}".strip())
                break
            time.sleep(0.2)
        if first is None:
            self.step("sd: pulled", "fail", "the card still answered after 10 minutes")
            return
        # What the next requests answer while it is out.
        for _ in range(5):
            status, code = probe()
            seen.append(f"{status} {code}".strip())
            time.sleep(0.5)
        ok = first[0] == 503 and first[1] == "no_sd_card" and all(
            s == "503 no_sd_card" for s in seen)
        self.step("sd: pulled: 503 no_sd_card at once", "pass" if ok else "fail",
                  "answers: " + ", ".join(seen))
        self.say("PUT THE SD CARD BACK NOW. Waiting for the remount...")
        back_from = time.time()
        while time.time() - back_from < 600:
            status, code = probe()
            if status == 200:
                break
            time.sleep(0.5)
        if status != 200:
            self.step("sd: put back: mounted again", "fail", "not mounted within 10 minutes")
            return
        # From the moment the card went back in is unknown: from the prompt.
        self.step("sd: put back: mounted again", "pass",
                  f"listing answers 200 {time.time() - back_from:.1f} s after the prompt")
        runner = self.api.get("/api/v1/runner")
        if runner.get("active") and (not runner.get("tsr") or runner.get("accessory")):
            prog = ROOT / "target/atarist/test/gemdos-io/dist/GDTEST.TOS"
            self.api.put_file(prog.name, prog.read_bytes())
            result = st_programs.run_program(self.api, prog.name, 120)
            self.step("sd: GEMDRIVE after the remount", "pass" if result["ok"] and
                      result["exit_code"] == 0 else "fail", result["detail"])

    def check_transfer(self):
        """--check transfer: a file of --transfer-mb up and down, byte for
        byte; then an upload cut off half way, which must leave nothing on the
        card."""
        mb = self.args.transfer_mb
        before = self.api.get("/api/v1/system/health")
        data = os.urandom(mb * 1024 * 1024)
        start = time.time()
        status = self.api.put_file("XFER.BIN", data)
        up = time.time() - start
        if not self.step(f"transfer: {mb} MB up", "pass" if status in (200, 201) else "fail",
                         f"HTTP {status} in {up:.1f} s ({len(data) / up / 1024:.0f} KB/s)"):
            return
        start = time.time()
        back = self.api.get_file("XFER.BIN")
        down = time.time() - start
        same = back is not None and hashlib.md5(back).digest() == hashlib.md5(data).digest()
        self.step(f"transfer: {mb} MB down", "pass" if same else "fail",
                  f"{'identical' if same else 'DIFFERENT' if back else 'not read'}"
                  f" in {down:.1f} s ({len(data) / down / 1024:.0f} KB/s)")
        self.api.delete_file("XFER.BIN")

        # An upload whose client goes away half way.
        host, _, port = self.args.host.partition(":")
        with socket.create_connection((host, int(port or 80)), timeout=10) as sock:
            sock.sendall(b"PUT /api/v1/gemdrive/files/XFERCUT.BIN?overwrite=1 HTTP/1.1\r\n"
                         b"Host: x\r\nContent-Length: 4194304\r\n\r\n" + data[:300000])
        time.sleep(3)
        listing = self.api.json("GET", "/api/v1/gemdrive/files?path=/")[1]
        names = {e.get("name") for e in listing.get("entries", [])}
        left = sorted(n for n in names if n in ("XFERCUT.BIN", "UPLOAD~0.TMP", "UPLOAD~1.TMP"))
        problems = st_programs.health_problems(before, self.api.get("/api/v1/system/health"))
        self.step("transfer: upload cut off", "fail" if left or problems else "pass",
                  "; ".join(([f"left on the card: {', '.join(left)}"] if left else []) + problems)
                  or "nothing left on the card, health clean")

    def check_locked(self):
        """--check locked: while HOLDOPEN.TOS has HOLD.TXT open, a download or
        a delete of it answers 409 and leaves it alone; once it has ended,
        both work."""
        prog = ROOT / "target/atarist/test/hold-open/dist/HOLDOPEN.TOS"
        if not prog.is_file():
            self.step("locked", "skipped", f"{prog.relative_to(ROOT)} not built")
            return
        self.api.delete_file("HOLD.TXT")
        status = self.api.put_file(prog.name, prog.read_bytes())
        if not self.step("locked: upload HOLDOPEN.TOS", "pass" if status in (200, 201) else "fail",
                         f"HTTP {status}"):
            return
        before = self.api.get("/api/v1/runner")
        started = time.time()
        status, reply = self.api.json("POST", "/api/v1/runner/run", {"path": "/HOLDOPEN.TOS"})
        if not self.step("locked: HOLDOPEN.TOS started", "pass" if status == 202 else "fail",
                         f"HTTP {status} {reply.get('code', '')}"):
            return
        while time.time() - started < 30 and "HOLDOPEN: open" not in self.http_channel.text():
            time.sleep(0.2)
        if not self.step("locked: HOLD.TXT open", "pass" if "HOLDOPEN: open" in
                         self.http_channel.text() else "fail",
                         "the program said so on the debug channel"):
            return
        get_status, _ = self.api.request("GET", "/api/v1/gemdrive/files/HOLD.TXT")
        del_status, _ = self.api.request("DELETE", "/api/v1/gemdrive/files/HOLD.TXT")
        self.step("locked: download and delete refused while open",
                  "pass" if (get_status, del_status) == (409, 409) else "fail",
                  f"download {get_status}, delete {del_status} (409 both)")
        result = st_programs.wait_program(self.api, before, started, 60)
        self.step("locked: HOLDOPEN.TOS ended", "pass" if result["ok"] and
                  result["exit_code"] == 0 else "fail", result["detail"])
        data = self.api.get_file("HOLD.TXT")
        ok = data == b"held open by HOLDOPEN.TOS\n"
        del_status = self.api.delete_file("HOLD.TXT")
        self.step("locked: download and delete once closed",
                  "pass" if ok and del_status == 204 else "fail",
                  f"content {'as written' if ok else repr(data)[:40]}, delete {del_status}")

    def largest_free_block(self, rnd: str) -> int | None:
        """Run LOADTEST.TOS (its checks must pass too) and read the largest
        free block it reports before it starts: what GEMDOS has left."""
        prog = ROOT / "target/atarist/test/loader/dist/LOADTEST.TOS"
        self.api.put_file(prog.name, prog.read_bytes())
        result = st_programs.run_program(self.api, prog.name, 300)
        text = (self.api.get_file("LOADTEST.LOG") or b"").decode(errors="replace")
        match = re.search(r"largest free block before: (\d+)", text)
        ok = result["ok"] and result["exit_code"] == 0 and match is not None
        self.step(f"soak: LOADTEST {rnd}", "pass" if ok else "fail",
                  f"{result['detail']}; largest free block "
                  f"{match.group(1) if match else 'not reported'}")
        return int(match.group(1)) if match else None

    def soak_cycle(self, prog: Path, execs: int) -> str | None:
        """load, exec `execs` times, unload; None when all went right, else
        what did not."""
        status, reply = self.api.json("POST", "/api/v1/runner/load",
                                      {"path": "/" + prog.name, "cmdline": ""})
        if status != 200 or not reply.get("loaded"):
            return f"load {prog.name}: {status} {reply.get('code', '')} {reply.get('gemdos_errno', '')}"
        for n in range(execs):
            before = self.api.get("/api/v1/runner")
            started = time.time()
            status, reply = self.api.json("POST", "/api/v1/runner/exec", {})
            if status != 202:
                return f"exec {prog.name} #{n + 1}: {status} {reply.get('code', '')}"
            result = st_programs.wait_program(self.api, before, started, 120,
                                              command="PEXEC_EXEC")
            if not result["ok"] or result["exit_code"] != 0:
                return f"exec {prog.name} #{n + 1}: {result['detail']}"
        status, reply = self.api.json("POST", "/api/v1/runner/unload", {})
        if status != 200 or not reply.get("unloaded"):
            return f"unload {prog.name}: {status} {reply.get('code', '')} {reply.get('gemdos_errno', '')}"
        return None

    def check_soak(self):
        """--check soak: the Runner's load, exec and unload, --soak-cycles
        times over three programs (a program kept loaded is exec'd twice
        when it keeps no state between runs), with GEMDOS's largest free
        block measured by LOADTEST before and after: it must not shrink."""
        progs = [(ROOT / "target/atarist/test/gemdos-io/dist/GDTEST.TOS", 1),
                 (ROOT / "target/atarist/test/hello-debug/dist/HELLODBG.TOS", 2),
                 (ROOT / "target/atarist/test/conterm/dist/CONTERM.TOS", 2)]
        for prog, _ in progs:
            self.api.put_file(prog.name, prog.read_bytes())
        health_before = self.api.get("/api/v1/system/health")
        free_before = self.largest_free_block("before")
        started = time.time()
        problem, done = None, 0
        for cycle in range(1, self.args.soak_cycles + 1):
            for prog, execs in progs:
                problem = self.soak_cycle(prog, execs)
                if problem:
                    break
                done += 1
            if problem:
                problem = f"cycle {cycle}: {problem}"
                break
        loads = len(progs) * self.args.soak_cycles
        problems = ([problem] if problem else []) + st_programs.health_problems(
            health_before, self.api.get("/api/v1/system/health"))
        self.step(f"soak: {self.args.soak_cycles} cycles of load, exec, unload",
                  "fail" if problems else "pass",
                  "; ".join(problems) or f"{done} of {loads} loads, "
                  f"{sum(e for _, e in progs) * self.args.soak_cycles} execs, in "
                  f"{time.time() - started:.0f} s")
        free_after = self.largest_free_block("after")
        if free_before is not None and free_after is not None:
            self.step("soak: no memory lost", "pass" if free_after == free_before else "fail",
                      f"largest free block {free_before} before, {free_after} after")

    def check_cache(self):
        """--check cache: with a Mega STE's cache on, bit 0 of every word the
        ST sends is lost. MSTESPD.TOS leaves it on, by run and by load and
        exec: each end must be reported. Then DBGBYTES.TOS, whose judge.py
        reads what arrived. EmuMD cannot show either. It leaves the machine at
        16 MHz."""
        if (self.machine_report or {}).get("machine") != "megaste":
            self.step("cache", "skipped", "only a Mega STE has this cache")
            return
        speed = ROOT / "target/atarist/test/mste-speed/dist/MSTESPD.TOS"
        sender = ROOT / "target/atarist/test/debug-bytes/dist/DBGBYTES.TOS"
        for prog in (speed, sender):
            self.api.put_file(prog.name, prog.read_bytes())

        def started(what, path, body, command):
            before, start = self.api.get("/api/v1/runner"), time.time()
            status, reply = self.api.json("POST", path, body)
            result = (st_programs.wait_program(self.api, before, start, 60, command=command)
                      if status == 202 else
                      {"ok": False, "exit_code": None,
                       "detail": f"answered {status} {reply.get('code', '')}"})
            return self.step(f"cache: {what}", "pass" if result["ok"] and
                             result["exit_code"] == 0 else "fail", result["detail"])

        on = {"path": "/" + speed.name, "cmdline": "16"}
        for n in (1, 2):
            if not started(f"run, cache left on #{n}", "/api/v1/runner/run", on, "EXECUTE"):
                return  # the Runner is stuck: `runner reset`
        status, reply = self.api.json("POST", "/api/v1/runner/load", on)
        if not self.step("cache: load", "pass" if status == 200 and reply.get("loaded") else "fail",
                         f"HTTP {status} {reply.get('code', '')}"):
            return
        if not started("exec, cache left on", "/api/v1/runner/exec", {}, "PEXEC_EXEC"):
            return
        self.api.json("POST", "/api/v1/runner/unload", {})
        if not started("DBGBYTES.TOS", "/api/v1/runner/run",
                       {"path": "/" + sender.name, "cmdline": ""}, "EXECUTE"):
            return
        time.sleep(2)  # what is still on its way
        judge = subprocess.run([sys.executable, str(sender.parent.parent / "judge.py"),
                                str(self.work / "debug.txt")], capture_output=True, text=True)
        (self.work / "bytes.txt").write_text(judge.stdout + judge.stderr)
        self.step("cache: every byte value", "pass" if judge.returncode == 0 else "fail",
                  f"{judge.returncode} series wrong (bytes.txt)" if judge.returncode else
                  "as expected in both forms (bytes.txt)")

    def check_reset_run(self):
        """--check reset-run: `runner reset`, then `runner run` at once is
        refused (503) until the Runner is back; then a program runs."""
        prog = self.programs()[0][0].name if self.programs() else None
        status, _ = self.api.json("POST", "/api/v1/runner/reset")
        if not self.step("reset: runner reset", "pass" if status in (200, 202) else "fail",
                         f"HTTP {status}"):
            return
        start, codes, back = time.time(), [], None
        while time.time() - start < 120:
            code, reply = self.api.json("POST", "/api/v1/runner/run", {"path": "/" + (prog or "X")})
            codes.append(code)
            if code == 202 or (code not in (503,) and code != 409):
                back = time.time() - start
                break
            time.sleep(0.5)
        refused = codes and codes[0] == 503
        self.step("reset: run refused while restarting", "pass" if refused else "fail",
                  f"first answer {codes[0] if codes else None}, {codes.count(503)} x 503")
        if back is None:
            self.step("reset: Runner back", "fail", "no run accepted within 120 s")
            return
        if codes[-1] == 202:
            # That run was accepted: wait for it, so the next check starts clean.
            end = time.time() + self.args.run_timeout
            while time.time() < end and self.api.get("/api/v1/runner").get("busy"):
                time.sleep(0.5)
        self.step("reset: Runner back", "pass" if codes[-1] == 202 else "fail",
                  f"run accepted after {back:.1f} s" if codes[-1] == 202 else f"answered {codes[-1]}")

    def run_programs(self, health):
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

    def run_one(self, prog: Path, expect: int, rnd: int, health_before: dict):
        name = f"run {prog.name}" + (f" #{rnd}" if self.args.rounds > 1 else "")
        stop, thread, calls = self.during()
        uart = next((cap for cap in self.serial if cap.name == "uart console"), None)
        result = st_programs.run_program(self.api, prog.name, self.args.run_timeout,
                                         trace=uart.text if uart else (lambda: ""))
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
        verdict = "PASS" if failed == 0 and skipped == 0 else "FAIL" if failed else "INCOMPLETE"
        print(f"\n{verdict}  {self.machine}: {len(self.steps)} steps, {failed} failed, "
              f"{skipped} skipped  ({self.work.relative_to(ROOT)})")
        return failed + skipped

    def write_report(self):
        failed = sum(s["result"] == "fail" for s in self.steps)
        skipped = sum(s["result"] == "skipped" for s in self.steps)
        report = {"host": self.args.host, "machine": self.machine,
                  "st": getattr(self, "machine_report", None), "build": self.build,
                  "time": time.strftime("%Y-%m-%d %H:%M:%S"), "steps": self.steps,
                  "failed": failed, "skipped": skipped,
                  "channels": getattr(self, "channels", [])}
        (self.work / "report.json").write_text(json.dumps(report, indent=2) + "\n")
        for ch in report["channels"]:
            print(f"  {ch['channel']:18} {ch['bytes']:>8} bytes  {ch['file']}  ({ch['source']})")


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
    ap.add_argument("--check", action="append", default=[],
                    choices=["transfer", "wifi", "sd-pull", "locked", "soak", "cache", "reset-run"],
                    help="transfer: a file up and down, and an upload cut off; wifi: the "
                    "device rejoins by itself (debug build, probe); sd-pull: pull the card "
                    "and put it back when told; locked: a file "
                    "a program has open answers 409 (HOLDOPEN.TOS); soak: --soak-cycles of the "
                    "Runner's load, exec and unload, memory measured before and after; "
                    "cache: on a Mega STE, a program that leaves the cache on is reported, and "
                    "every byte value arrives on the debug channel; "
                    "reset-run: runner reset, "
                    "then run refused until the Runner is back (repeatable)")
    ap.add_argument("--transfer-mb", type=int, default=4, metavar="N",
                    help="size of --check transfer's file (default 4; the device "
                         "takes up to 64)")
    ap.add_argument("--soak-cycles", type=int, default=20, metavar="N",
                    help="cycles for --check soak (default 20)")
    ap.add_argument("--machine", help="name the machine (default: read over the probe)")
    ap.add_argument("--no-swd", action="store_true", help="do not use the Debug Probe")
    ap.add_argument("--no-serial", action="store_true",
                    help="capture neither the UART console nor USB CDC (EmuMD has neither)")
    ap.add_argument("--uart", metavar="PORT", help="the probe's UART (default: found by name)")
    ap.add_argument("--cdc", metavar="PORT",
                    help="the Multi-device's USB CDC (default: the USB port named Pico)")
    ap.add_argument("--http-timeout", type=float, default=10, metavar="SECONDS")
    args = ap.parse_args()
    if not args.run and not args.check:
        ap.error("give at least one --run PROG or --check")
    if "reset-run" in args.check and not args.run:
        ap.error("--check reset-run runs the first --run PROG once the Runner is back")
    for prog, _ in ((Path(a.partition("@")[0]), 0) for a in args.run or []):
        if not prog.is_file():
            ap.error(f"{prog}: no such file (build the test programs first)")
    return Check(args).run()


if __name__ == "__main__":
    sys.exit(main())
