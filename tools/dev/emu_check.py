#!/usr/bin/env python3
"""Boot the DevOps firmware in EmuMD's Hatari and check it end to end.

For each machine it builds a fresh microSD folder and flash in
tools/dev/logs/emu/<time>-<machine>/, lets the firmware's first run write its
settings (the seed run), turns Wi-Fi on in the Booster's settings (as the
Booster does on a device), then boots again with the firmware's port 80
reachable from this computer and checks, in order:

  gemdrive   the firmware has its GEMDRIVE folder ready
  http       the HTTP API answers GET /api/v1/ping
  machine    GET /api/v1/system/machine names the machine and the TOS it
             booted, as the TOS image's own OS header says, and its RAM
             agrees with _phystop
  menu       the setup menu fills the screen (menu.png), in pixels twice as
             wide as the screenshot's: a Falcon's own modes showed it squeezed
             into the top, and ST medium every pair of characters twice
  upload     a file of many TCP windows arrives on the card whole
  runner     the boot countdown has started the Runner on the ST
             (--mode g instead presses [G] on the menu: GEMDRIVE installs, TOS
             goes on to the desktop and loads DEVOPS.ACC, the GEMDRIVE
             Runner's accessory, and --run programs go through it)
  memory     runner meminfo and runner adv meminfo give the RAM of the
             check-in, and no banks on a Falcon and a TT
  run PROG   (with --run) sidecart.py runner run PROG ends with exit 0
             (PROG@N: with exit N)
  menu bar   (with --mode g and --run) the top of the desktop is as it was
             before the programs (bar-before.png, bar-after.png), the screen is
             at the same address, and with
             --desktop it started in the mode asked for
  memory test (with --memory-test, on a machine whose TOS has one) TOS tests
             the memory after the cartridge has started: all the blocks it
             should (fewer with "key"), and none of DevOps's 16 KB; with
             "floppy", after the boot sector of a disk in A: has called GEMDOS
  reset      (with --reset warm|cold) the ST is reset and boots into the
             firmware again; with --mode g and --run, the first program runs
             again from the desktop

It saves a screenshot of the ST's screen at the end of each machine's run
(screen.png) and what programs sent on the debug channel ($FBFC00 + 2 * byte)
(debug.txt), and prints PASS or FAIL per machine; the exit code is 1 if any
machine failed. A PASS only says the milestones were reached: what a program
shows on the screen still needs someone to look at the screenshot.

EmuMD times nothing: the bus, timing, USB and the radio are for the device.

Usage:
  tools/dev/emu_check.py                          ST, STE and Mega STE
  tools/dev/emu_check.py --machine ste --run target/atarist/test/hello-debug/dist/HELLODBG.TOS
  tools/dev/emu_check.py --mode g --reset warm    [G], then a warm reset
  tools/dev/emu_check.py --machine falcon --mode g --memory-test
  tools/dev/emu_check.py --no-build --keep 30     keep each run up 30 s more
"""
import argparse
import itertools
import json
import os
import re
import shlex
import shutil
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
import traceback
import urllib.request
import zlib
from pathlib import Path

DEV = Path(__file__).resolve().parent
ROOT = DEV.parent.parent
sys.path.insert(0, str(DEV))
import md_settings  # noqa: E402

MDFW = [str(DEV / "mdfw.sh")]
SIDECART = [sys.executable, str(ROOT / "cli" / "sidecart.py")]
MACHINES = {  # Hatari machine, TOS image linked in emu/tos/ (emu/README.md)
    "st": ("st", "emu/tos/tos104uk.img"),
    "ste": ("ste", "emu/tos/tos162uk.img"),
    "megaste": ("megaste", "emu/tos/tos206uk.img"),
}
# Older TOS, an ST with one bank of 512 KB or 2 MB, a Falcon with 4 and 14 MB
# and one that starts in ST medium, and a TT, checked on request (--machine
# st100 / st102 / st512 / st2m / falcon / falcon14 / falconmed / tt /
# ttram: one with TT RAM), not by "all".
EXTRA_MACHINES = {
    "st100": ("st", "emu/tos/tos100uk.img"),
    "st102": ("st", "emu/tos/tos102uk.img"),
    "st512": ("st", "emu/tos/tos104uk.img"),
    "st2m": ("st", "emu/tos/tos104uk.img"),
    "falcon": ("falcon", "emu/tos/tos404.img"),
    "falcon14": ("falcon", "emu/tos/tos404.img"),
    "falconmed": ("falcon", "emu/tos/tos404.img"),
    "tt": ("tt", "emu/tos/tos306uk.img"),
    "ttram": ("tt", "emu/tos/tos306uk.img"),
}
# TOS 2, 3 and 4 test the memory once the cartridge has started, unless the boot
# delay is over: where the TOS image here looks at the clock for it, where the
# test starts, and where it writes the 128 KB block at d1. It tests from _membot
# rounded up to _memtop (TOS 4: the screen) rounded down.
MEMORY_TEST = {"tos206uk": (0xE0097A, 0xE05B7E, 0xE05F04),
               "tos306uk": (0xE009A2, 0xE05F70, 0xE062E6),
               "tos404": (0xE0098E, 0xE0795C, 0xE07CCC)}
ZONE = 16 * 1024  # what DevOps takes, from _memtop up
BLOCK = 128 * 1024
# After its test TOS 3.06 gives the drives the rest of 80 s, many minutes here: the
# clock is put at their end, as TOS does itself when it stops waiting.
DRIVES_WAIT = {"tos306uk": 0xE009C8}


def boot_floppy():
    """A 720 KB disk whose boot sector prints a line with GEMDOS and goes back."""
    code = bytes.fromhex("487A000E" "3F3C0009" "4E41" "5C8F" "7000" "4E75")
    sector = (b"\x60\x1c" + bytes(9)
              + struct.pack("<HBHBHHBHHHH", 512, 2, 1, 2, 112, 1440, 0xF9, 3, 9, 2, 0)
              + code + b"Boot sector\r\n\0")
    sector = sector.ljust(510, b"\0")
    total = sum(struct.unpack(">255H", sector))
    return (sector + struct.pack(">H", (0x1234 - total) & 0xFFFF)).ljust(1440 * 512, b"\0")


VMODE = {"falconmed": 0x0089}  # the start-up mode in the Falcon's NVRAM
MEMSIZE = {"st512": "0", "st2m": "2", "falcon": "4", "falconmed": "4", "falcon14": "14"}  # Hatari's --memsize in MB; 0: 512 KB
# What system/machine should then say.
RAM_KB = {"st512": 512, "st2m": 2048, "falcon": 4096, "falconmed": 4096, "falcon14": 14336}
FIRST_PORT = 8080
# The family GET /api/v1/system/machine should name for each (Hatari sets
# the _MCH cookie; TOS 1.00 to 1.04 have no cookie jar, so 0: "st").
EXPECTED_MACHINE = {"st": "st", "ste": "ste", "megaste": "megaste",
                    "st100": "st", "st102": "st", "st512": "st", "st2m": "st",
                    "falcon": "falcon", "falcon14": "falcon",
                    "falconmed": "falcon", "tt": "tt", "ttram": "tt"}
# Hatari's, in MB. A TT has 32-bit addresses; Hatari's default is 24.
TTRAM = {"tt": ["--addr24", "off", "--ttram", "0"],
         "ttram": ["--addr24", "off", "--ttram", "16"]}


def tos_header(image: Path) -> dict:
    """What the endpoint should say of a TOS image, read from its own OS
    header: os_version ($02), os_date ($18, BCD MMDDYYYY), os_conf ($1C)."""
    data = image.read_bytes()[:0x20]
    version, = struct.unpack_from(">H", data, 0x02)
    date, = struct.unpack_from(">I", data, 0x18)
    conf, = struct.unpack_from(">H", data, 0x1C)
    return {"version": f"{version >> 8:X}.{version & 0xFF:02X}",
            "date": f"{date & 0xFFFF:04X}-{date >> 24:02X}-{(date >> 16) & 0xFF:02X}",
            "country": conf >> 1, "pal": bool(conf & 1)}


def nvram(mode: int) -> bytes:
    """A Falcon's NVRAM as Hatari keeps it in hatari.nvram: its defaults with
    another video mode, and the checksum."""
    data = bytearray(50)
    data[8:17] = 17, 46, 32, 1, 255, 0, 1, 10, 135
    data[14:16] = mode >> 8, mode & 0xFF
    total = sum(data[:48]) & 0xFF
    data[48:] = total ^ 0xFF, total
    return bytes(data)


def png_rows(png: Path) -> list:
    """The rows of a screenshot without Hatari's status bar, each a list of
    pixels of three bytes."""
    data, pos, idat, plte = png.read_bytes(), 8, b"", b""
    while pos < len(data):
        size, kind = struct.unpack_from(">I4s", data, pos)
        body = data[pos + 8:pos + 8 + size]
        if kind == b"IHDR":
            width, height, depth, colour = struct.unpack_from(">IIBB", body)
        elif kind == b"PLTE":
            plte = body
        elif kind == b"IDAT":
            idat += body
        pos += size + 12
    if depth != 8 or colour not in (2, 3, 6):
        raise ValueError(f"PNG depth {depth}, colour type {colour}")
    bpp = {2: 3, 3: 1, 6: 4}[colour]
    raw, stride, rows = zlib.decompress(idat), width * bpp, []
    prev = bytearray(stride)
    for y in range(height - 40):  # the status bar
        at = y * (stride + 1)
        how, row = raw[at], bytearray(raw[at + 1:at + 1 + stride])
        for i in range(stride if how else 0):
            a = row[i - bpp] if i >= bpp else 0
            b, c = prev[i], prev[i - bpp] if i >= bpp else 0
            if how == 4:
                p = a + b - c
                a = min((a, b, c), key=lambda v: abs(p - v))
            row[i] = (row[i] + (0, a, b, (a + b) // 2, a)[how]) & 0xFF
        prev = row
        line = [bytes(row[i:i + bpp][:3]) for i in range(0, stride, bpp)]
        if colour == 3:
            line = [plte[3 * p[0]:3 * p[0] + 3] for p in line]
        rows.append(line)
    return rows


def menu_ink(png: Path) -> tuple:
    """Of a screenshot: how far down the lowest row with black and white in it
    is, and how many of the black runs in such rows are an odd number of pixels
    long, both from 0 to 1."""
    rows, lowest, runs, odd = png_rows(png), 0, 0, 0
    for y, line in enumerate(rows):
        pixels = set(line)
        if b"\0\0\0" in pixels and any(min(p) > 200 for p in pixels):
            lowest = y
            lengths = [len(list(run)) for black, run
                       in itertools.groupby(line, lambda p: p == b"\0\0\0") if black]
            runs += len(lengths)
            odd += sum(n % 2 for n in lengths)
    return lowest / len(rows), odd / max(runs, 1)


# ST keyboard scancodes of the letters, for keys on the setup menu.
SCANCODES = dict(zip("qwertyuiop", range(0x10, 0x1A)))
SCANCODES.update(zip("asdfghjkl", range(0x1E, 0x27)))
SCANCODES.update(zip("zxcvbnm", range(0x2C, 0x33)))
SCANCODES.update({"1": 0x02, "2": 0x03, ".": 0x1C})  # . for Return


class Run:
    """One machine's check: its folder, its Hatari, its milestones."""

    def __init__(self, machine, port, args, stamp):
        self.machine, self.port, self.args = machine, port, args
        self.work = DEV / "logs" / "emu" / f"{stamp}-{machine}"
        self.sd, self.flash = self.work / "sd", self.work / "flash.bin"
        self.log, self.fifo = self.work / "run.log", self.work / "cmd.fifo"
        self.results = []  # (name, ok, detail)

    def mdfw_run(self, frames, log, options, extra=(), timeout=None):
        hatari, tos = {**MACHINES, **EXTRA_MACHINES}[self.machine]
        cmd = MDFW + ["run", "--headless", "--no-user-config", "-V",
                      "--frames", str(frames), "--machine", hatari,
                      "--tos", str(ROOT / tos), "--sd", str(self.sd),
                      "--log", str(log), "--timeout", str(timeout or 600)]
        env = dict(os.environ)
        if self.machine in VMODE:  # Hatari reads it from its (empty) home
            real = env.get("EMUMD_HATARI") or str(
                DEV / "builds/emumd-cache/hatari-fork/build/src/hatari")
            (self.work / "hatari.nvram").write_bytes(nvram(VMODE[self.machine]))
            start = self.work / "hatari.sh"
            start.write_text(
                "#!/bin/sh\n"
                'for d in "$HOME/Library/Application Support/Hatari" "$HOME/.config/hatari"; do\n'
                f'  mkdir -p "$d" && cp {shlex.quote(str(self.work / "hatari.nvram"))} "$d/"\n'
                f'done\nexec {shlex.quote(real)} "$@"\n')
            start.chmod(0o755)
            env["EMUMD_HATARI"] = str(start)
        for opt in options:  # flash= last: older EmuMDs read it to the end
            cmd += ["-O", opt]
        if extra:
            cmd += ["--"] + list(extra)
        # Its own process group: Hatari ignores SIGTERM, and killing mdfw
        # alone would leave it running and holding its port. No stdin: its
        # debugger would wait there after a breakpoint.
        return subprocess.Popen(cmd, cwd=ROOT, env=env, stdin=subprocess.DEVNULL,
                                stdout=subprocess.DEVNULL,
                                stderr=subprocess.STDOUT, start_new_session=True)

    def stop(self, proc, wait=15):
        try:
            proc.wait(timeout=wait)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.wait()

    def record(self, name, ok, detail=""):
        self.results.append((name, ok, detail))
        print(f"  {self.machine:8} {'PASS' if ok else 'FAIL'}  {name}  {detail}",
              flush=True)
        return ok

    def wait_log(self, text, timeout, count=1):
        end = time.time() + timeout
        while time.time() < end:
            if (self.log.exists()
                    and self.log.read_text(errors="replace").count(text) >= count):
                return True
            if self.proc.poll() is not None or self.halted():
                return False
            time.sleep(0.5)
        return False

    def halted(self):
        return self.log.exists() and "CPU halted" in self.log.read_text(errors="replace")

    def debug_stream(self):
        """curl copying the HTTP debug stream to debug.txt, until terminated."""
        url = f"http://127.0.0.1:{self.port}/api/v1/debug/log"
        return subprocess.Popen(["curl", "-s", "--no-buffer", "-o",
                                 str(self.work / "debug.txt"), url])

    def http(self, path, timeout=3):
        url = f"http://127.0.0.1:{self.port}{path}"
        with urllib.request.urlopen(url, timeout=timeout) as reply:
            return reply.read().decode(errors="replace")

    def cli(self, *argv):
        out = subprocess.run(SIDECART + ["--host", f"127.0.0.1:{self.port}"]
                             + list(argv), capture_output=True, text=True,
                             timeout=60)
        return out.returncode, (out.stdout + out.stderr).strip()

    def hatari(self, command):
        with open(self.fifo, "w") as fifo:  # one command per write
            fifo.write(command + "\n")
        time.sleep(0.5)

    def run(self):
        """check(), with a fault of its own as a failure: the thread would end
        there, and only what was recorded before would be judged."""
        try:
            self.check()
        except Exception as err:
            traceback.print_exc()
            self.record("check", False, repr(err))

    def check(self):
        with socket.socket() as probe:
            if probe.connect_ex(("127.0.0.1", self.port)) == 0:
                return self.record("start", False, f"port {self.port} is taken: "
                                   "another Hatari still running?")
        if self.work.exists():
            shutil.rmtree(self.work)
        (self.sd / "devops").mkdir(parents=True)

        # Seed: the firmware's first run writes its settings to flash.
        seed = self.mdfw_run(300, self.work / "seed.log", [f"flash={self.flash}"],
                             timeout=180)
        self.stop(seed, 120)  # a Falcon takes longer than the others
        if not self.flash.exists():
            return self.record("seed", False, "no flash written")
        self.flash.write_bytes(md_settings.set_values(
            self.flash.read_bytes(), {"WIFI_MODE": "1"}, md_settings.GLOBAL))
        if self.args.mode == "g":
            # The boot countdown starts when the firmware's loop does, not
            # when the menu shows: a slow ST (the Mega STE's memory test, a
            # busy host) reached the menu with it run out, and it started
            # [U] before [G] could be pressed. It starts the mode used last.
            self.flash.write_bytes(md_settings.set_values(
                self.flash.read_bytes(), {"BOOT_MODE": "G"}))
        for prog, _ in self.programs():
            shutil.copy(prog, self.sd / "devops" / Path(prog).name)
        if self.args.exec:
            shutil.copy(self.args.exec, self.sd / "devops" / Path(self.args.exec).name)
        for prog in self.args.auto or []:
            (self.sd / "devops" / "AUTO").mkdir(exist_ok=True)
            # TOS runs only *.PRG from the AUTO folder.
            shutil.copy(prog, self.sd / "devops" / "AUTO" / (Path(prog).stem + ".PRG"))
        if self.args.desktop:
            self.start_desktop_in(self.args.desktop)
        if "n" in (self.args.menu_keys or ""):
            # An accessory from an earlier boot, for [N] to remove.
            shutil.copy(ROOT / "target/atarist/dist/DEVOPS.ACC", self.sd / "devops")

        self.proc = self.mdfw_run(
            10 ** 6, self.log,
            [f"wifi_forward=tcp:{self.port}:80", f"flash={self.flash}"],
            ["--cmd-fifo", str(self.fifo), "--screenshot-dir", str(self.work),
             "--confirm-quit", "false"]
            + (["--memsize", MEMSIZE[self.machine]] if self.machine in MEMSIZE else [])
            + TTRAM.get(self.machine, [])
            + self.memory_test_options()
            # More Hatari options for a hunt, e.g. "--trace gemdos,cpu_exception".
            + os.environ.get("EMU_CHECK_HATARI_ARGS", "").split(),
            timeout=self.args.timeout)
        try:
            self.milestones()
        finally:
            if self.args.keep:
                time.sleep(self.args.keep)
            if self.proc.poll() is None and self.fifo.exists():
                self.hatari("hatari-shortcut screenshot")
                time.sleep(1)
                self.hatari("hatari-shortcut quit")
            self.stop(self.proc)
            shots = sorted(self.work.glob("grab*.png"))
            if shots:
                shots[-1].rename(self.work / "screen.png")

    def milestones(self):
        if not self.record("gemdrive", self.wait_log(
                "GEMDRIVE folder '/devops' ready.", 60)):
            return
        ok = self.wait_log("http_server: listening on :80", 60)
        if ok:
            try:
                ok = '"ok":true' in self.http("/api/v1/ping")
            except OSError as err:
                ok = False
                print(f"    {err}")
        if not self.record("http", ok, f"port {self.port}"):
            return
        self.check_machine()
        self.check_menu()
        self.check_upload()
        if self.args.mode == "g":
            # The menu is up once the app loop runs; [G] before the countdown.
            ok = self.wait_log("Start the app loop here", 60)
            if ok:
                for key in self.args.menu_keys or "":
                    self.hatari(f"hatari-event keypress 0x{SCANCODES[key]:02x}")
                    time.sleep(1)
                # [G] starts with command 4, or 6 with the GEMDRIVE Runner on
                # ([U] is 5, which the countdown sends when the key is lost):
                # press G until the firmware has it.
                for _ in range(3):
                    self.hatari("hatari-event keypress 0x22")  # G
                    ok = (self.wait_log("Sending command: 00000006", 5)
                          or "Sending command: 00000004" in
                          self.log.read_text(errors="replace"))
                    if ok:
                        break
                ok = ok and self.wait_log("GEMDRIVE SAVE_VECTORS", 60)
            if self.record("gemdrive mode", ok):
                if "n" in (self.args.menu_keys or ""):
                    # [N] turned the GEMDRIVE Runner off: its accessory is
                    # removed from the card and never starts.
                    time.sleep(10)
                    if self.args.memory_test:
                        self.record("desktop", self.wait_log("DESKTOP.INF", 300))
                        self.check_memory_test()
                    gone = not (self.sd / "devops" / "DEVOPS.ACC").exists()
                    quiet = "accessory HELLO" not in self.log.read_text(errors="replace")
                    self.record("runner off", gone and quiet,
                                "" if gone else "DEVOPS.ACC still on the card")
                    return self.reset()
                # The GEMDRIVE Runner (on by default) answers from DEVOPS.ACC
                # once GEM has loaded it.
                for prog in self.args.auto or []:
                    name = Path(prog).stem.upper() + ".PRG"
                    self.record(f"auto {name}", self.wait_log(
                        f"/devops/AUTO/{name}' (mode=0)", 60))
                if self.args.memory_test == "key":
                    # Any key ends the test.
                    end = time.time() + 60
                    while time.time() < end and not self.memory_blocks():
                        time.sleep(0.02)
                    self.hatari("hatari-event keypress 0x39")  # space
                up = self.wait_log("Runner: accessory HELLO",
                                   300 if self.args.memory_test else 120)
                if self.args.memory_test:
                    self.check_memory_test()
                if self.record("accessory", up):
                    self.check_memory()
                    self.run_programs()
            return self.reset()
        # With TT RAM on a busy computer it took 109 s.
        if not self.record("runner", self.wait_log("Runner: HELLO", 240)):
            return
        self.check_memory()
        self.run_programs()
        self.reset()

    def check_machine(self):
        """The ST's check-in, as the API reports it, against the TOS image."""
        _, tos_image = {**MACHINES, **EXTRA_MACHINES}[self.machine]
        want = tos_header(ROOT / tos_image)
        got, end = {}, time.time() + 30
        while time.time() < end:
            try:
                got = json.loads(self.http("/api/v1/system/machine"))
            except (OSError, ValueError):
                got = {}
            if got.get("checked_in") and got.get("tos"):
                break
            time.sleep(1)
        tos = got.get("tos") or {}
        problems = [f"{key} {tos.get(key)!r}, the image says {value!r}"
                    for key, value in want.items() if tos.get(key) != value]
        if got.get("machine") != EXPECTED_MACHINE[self.machine]:
            problems.append(f"machine {got.get('machine')!r} (_MCH {got.get('mch')}), "
                            f"expected {EXPECTED_MACHINE[self.machine]!r}")
        if got.get("phystop_mismatch") is not False:
            problems.append(f"phystop {got.get('phystop')} against ram_kb {got.get('ram_kb')}")
        if got.get("ram_kb") != RAM_KB.get(self.machine, got.get("ram_kb")):
            problems.append(f"ram_kb {got.get('ram_kb')}, expected {RAM_KB[self.machine]}")
        if not got.get("checked_in"):
            problems = ["the ST never checked in"]
        self.ram_kb = got.get("ram_kb")
        self.record("machine", not problems, "; ".join(problems) or
                    f"{got.get('machine')}, TOS {tos.get('version')} of {tos.get('date')}, "
                    f"country {tos.get('country')}, {'PAL' if tos.get('pal') else 'NTSC'}")

    def check_memory(self):
        """The Runner's memory report, from its loop and from its interrupt
        hook, against the check-in: the banks add up to the RAM, and a Falcon
        and a TT, which have no such banks, have none reported."""
        banks = EXPECTED_MACHINE[self.machine] not in ("falcon", "tt")
        problems, said = [], []
        for words in (["runner", "meminfo"], ["runner", "adv", "meminfo"]):
            rc, out = self.cli("--json", *words)
            try:
                got = json.loads(out)
            except ValueError:
                got = {}
            total = got.get("bank0_kb", -1) + got.get("bank1_kb", 0)
            said.append(f"phystop {got.get('phystop', 0) >> 10} KB, banks {total} KB")
            if (rc != 0 or got.get("phystop", 0) >> 10 != self.ram_kb
                    or got.get("decoded") is not banks
                    or total != (self.ram_kb if banks else 0)):
                problems.append(f"{' '.join(words)}: {said[-1] if got else out}")
        self.record("memory", not problems, "; ".join(problems) or said[0])

    def memory_test_options(self):
        """Hatari skips the test by itself (--fast-boot). On a slow computer the
        boot delay may be over too, so the clock is put back."""
        if not self.args.memory_test:
            return []
        _, tos = {**MACHINES, **EXTRA_MACHINES}[self.machine]
        clock, begin, block = MEMORY_TEST[Path(tos).stem]
        (self.work / "clock.ini").write_text("w $4ba 0 0 0 0\n")
        (self.work / "begin.ini").write_text("echo MEMORY-TEST-STARTS\\n\n")
        (self.work / "block.ini").write_text("e d1\n")
        start = self.work / "memtest.ini"
        start.write_text(f"b pc = ${clock:x} :once :quiet :file {self.work}/clock.ini\n"
                         f"b pc = ${begin:x} :once :quiet :file {self.work}/begin.ini\n"
                         f"b pc = ${block:x} :trace :quiet :file {self.work}/block.ini\n")
        if wait := DRIVES_WAIT.get(Path(tos).stem):
            (self.work / "waited.ini").write_text("w $4ba 0 0 $3e $80\n")
            with start.open("a") as more:
                more.write(f"b pc = ${wait:x} :once :quiet :file {self.work}/waited.ini\n")
        options = ["--fast-boot", "off", "--parse", str(start)]
        if self.args.memory_test == "floppy":
            (self.work / "boot.st").write_bytes(boot_floppy())
            (self.work / "floppy.ini").write_text("echo BOOT-SECTOR-RUNS\\n\n")
            with start.open("a") as more:  # TOS loads it at _dskbufp
                more.write(f"b pc = ($4c6).l :once :quiet :file {self.work}/floppy.ini\n")
            options += ["--disk-a", str(self.work / "boot.st")]
        return options

    def memory_blocks(self):
        return [int(n) for n in re.findall(r"^= .*?#(\d+) \(dec\)",
                                           self.log.read_text(errors="replace"), re.M)]

    def check_memory_test(self):
        """The blocks the test wrote, against those it should and DevOps's zone."""
        log = self.log.read_text(errors="replace")
        found = re.search(r"path read 0x([0-9A-F]+) from", log)
        zone = int(found.group(1), 16) if found else 0
        blocks = [b for b in self.memory_blocks() if b < 1 << 24]  # not TT RAM
        hit = [b for b in blocks if b < zone + ZONE and b + BLOCK > zone]
        first, end = BLOCK, zone
        if self.machine.startswith("falcon"):  # [G] raises _membot there
            first = -(-(zone + ZONE) // BLOCK) * BLOCK
            end = int(re.search(r"screen_base=0x([0-9A-F]+)", log).group(1), 16)
        whole = list(range(first, end // BLOCK * BLOCK, BLOCK))
        if self.args.memory_test == "key":
            ran = 0 < len(blocks) < len(whole) and blocks == whole[:len(blocks)]
        else:
            ran = blocks == whole
        if self.args.memory_test == "floppy":
            self.record("boot sector", 0 < log.find("BOOT-SECTOR-RUNS")
                        < log.find("MEMORY-TEST-STARTS"))
        self.record("memory test", bool(found) and "MEMORY-TEST-STARTS" in log
                    and ran and not hit,
                    f"{len(blocks)} of {len(whole)} blocks" + (f", ${min(blocks):X} to "
                    f"${max(blocks) + BLOCK - 1:X}" if blocks else "")
                    + f", DevOps at ${zone:X}" + (": written" if hit else ""))

    def check_menu(self):
        """The ST has checked in: the menu follows the start-up message. Looked
        for until a mode starts, whose screen may be full too."""
        depth, odd = 0.0, 0.0
        for _ in range(8):
            time.sleep(0.5)
            self.hatari("hatari-shortcut screenshot")
            time.sleep(0.5)
            log = self.log.read_text(errors="replace")
            shots = sorted(self.work.glob("grab*.png"))
            if any(f"Sending command: 0000000{n}" in log for n in (4, 5, 6)):
                break
            if shots:
                depth, odd = menu_ink(shots[-1].rename(self.work / "menu.png"))
            if depth > 0.6 and odd < 0.1:
                break
        self.record("menu", depth > 0.6 and odd < 0.1, f"down to {depth:.0%} of the screen"
                    + (f", {odd:.0%} of it in narrow pixels" if odd >= 0.1 else ""))

    def start_desktop_in(self, mode):
        """TOS's own desktop settings on the card with another screen mode, the
        last two bytes of the #E line, as Save Desktop writes it."""
        _, tos = {**MACHINES, **EXTRA_MACHINES}[self.machine]
        rom = (ROOT / tos).read_bytes()
        at = rom.index(b"#a000000")
        line = f"18 03 00 06 {mode >> 8:02X} {mode & 0xFF:02X}"
        inf, found = re.subn(rb"#E( [0-9A-F]{2})+", b"#E " + line.encode(),
                     rom[at:rom.index(b"\0", at)], count=1)
        if not found:
            raise ValueError("no #E line in TOS's desktop settings")
        (self.sd / "devops" / "NEWDESK.INF").write_bytes(inf)

    def registers(self, *names):
        """Words of the video hardware, by the last four digits of their address."""
        before = len(self.log.read_text(errors="replace"))
        for name in names:
            self.hatari(f"hatari-debug m w $ff{name} 1")
            time.sleep(1)
        log = self.log.read_text(errors="replace")[before:]
        return [int(v, 16) for name in names
                for v in re.findall(rf"FF{name}: ([0-9a-f]{{4}})", log, re.I)[-1:]]

    def check_desktop(self, mode):
        """The desktop is in the mode asked for: the words of a row and whether
        the lines are doubled, as the VIDEL has them in $FF8210 and $FF82C2
        (bit 1, interlace; on a VGA monitor bit 0, each line twice)."""
        across = (640 if mode & 8 else 320) * (1.2 if mode & 0x40 else 1)
        want = [int(across * (1 << (mode & 7)) / 16), bool(mode & 0x100)]
        got = self.registers("8210", "82C2")
        ok = len(got) == 2 and [got[0], bool(got[1] & (1 if mode & 0x10 else 2))] == want
        self.record("desktop mode", ok, f"$FF8210, $FF82C2: {' '.join(f'{v:04x}' for v in got)}; "
                    f"asked for {mode:X}")

    def desktop_shot(self, name):
        """A screenshot once two in a row are the same: the desktop draws itself
        after the accessory has started, later on a busy computer."""
        last = None
        for _ in range(15):
            time.sleep(1.5)
            self.hatari("hatari-shortcut screenshot")
            time.sleep(1.5)
            shots = sorted(self.work.glob("grab*.png"))
            if not shots:
                continue
            shot = shots[-1].rename(self.work / name)
            if shot.read_bytes() == last:
                return shot
            last = shot.read_bytes()
        return None

    def check_menu_bar(self, before, address):
        """The accessory puts back the desktop's menu bar, which a program's
        text was written over: the top of the screen is as it was, and the
        screen is where it was, not in memory the program has given back."""
        after = self.desktop_shot("bar-after.png")
        if not before or not after:
            return self.record("menu bar", False, "no screenshot")
        old, new = png_rows(before), png_rows(after)
        rows = [y for y in range(len(old) // 4) if old[y] != new[y]]
        self.record("menu bar", len(old) == len(new) and not rows,
                    f"rows {rows[0]} to {rows[-1]} differ" if rows else "")
        now = self.registers("8200", "8202")
        self.record("screen address", len(now) == 2 and now == address, " ".join(
            f"${v[0] & 255:02X}{v[1] & 255:02X}00" if len(v) == 2 else "unknown"
            for v in (address, now)))

    def odd_cookie_jar(self):
        """A TOS before 1.06 has no cookie jar and keeps the pointer through a
        reset: an odd one a program left crashed the next boot."""
        _, tos = {**MACHINES, **EXTRA_MACHINES}[self.machine]
        if (ROOT / tos).read_bytes()[2:4] < b"\x01\x06":
            self.hatari("hatari-debug w $5a0 0 1 $23 $45")
            time.sleep(0.5)

    def reset(self):
        if not self.args.reset:
            return
        boots = self.log.read_text(errors="replace").count("GEMDRIVE HELLO")
        self.odd_cookie_jar()
        self.hatari(f"hatari-shortcut {self.args.reset}reset")
        if (self.record(f"{self.args.reset} reset",
                        self.wait_log("GEMDRIVE HELLO", 120, count=boots + 1))
                and self.args.mode == "g" and self.programs()):
            # [G] starts again by itself.
            if self.record("accessory again", self.wait_log(
                    "Runner: accessory HELLO", 300, count=2)):
                self.run_programs(self.programs()[:1], len(self.programs()) + 1)

    def check_upload(self):
        """The main loop has to let a client send more after each window: an
        upload of less than one (5,840 bytes) works without it."""
        data = os.urandom(100_000)
        copy = self.sd / "devops" / "UPLOADED.BIN"
        url = f"http://127.0.0.1:{self.port}/api/v1/gemdrive/files/{copy.name}"
        try:
            with urllib.request.urlopen(urllib.request.Request(
                    url, data, method="PUT"), timeout=15) as reply:
                detail = f"HTTP {reply.status}"
        except OSError as err:
            detail = str(err)
        ok = (detail == "HTTP 201" and copy.exists()
              and copy.read_bytes() == data)
        copy.unlink(missing_ok=True)
        self.record("upload", ok, f"{len(data)} bytes, {detail}")

    def run_programs(self, programs=None, first=1):
        self.odd_cookie_jar()
        bar = None
        if self.args.mode == "g" and self.programs():
            bar = self.desktop_shot("bar-before.png")
            address = self.registers("8200", "8202")
            if self.args.desktop:
                self.check_desktop(self.args.desktop)
        reader = self.debug_stream()
        time.sleep(1)  # the stream shows only what comes after it opens
        try:
            for count, (prog, code) in enumerate(programs or self.programs(), start=first):
                name = Path(prog).name
                rc, out = self.cli("runner", "run", name)
                stop, during = self.start_during()
                ok = rc == 0 and self.wait_log("Runner: EXECUTE done",
                                               self.args.run_timeout, count)
                if during:
                    stop.set()
                    during.join()
                if ok and during:
                    # The repeated command may become the Runner's last one
                    # (a foreground `runner meminfo` does), so the program's
                    # exit code comes from the firmware's log.
                    done = [line for line in self.log.read_text(errors="replace").splitlines()
                            if "Runner: EXECUTE done" in line]
                    out = done[count - 1].split("DevOps: ")[-1]
                    ok = out.endswith(f"exit_code={code}")
                elif ok:
                    rc, out = self.cli("runner", "status")
                    ok = f"/{name} (exit={code})".upper() in out.upper()
                elif self.halted():
                    out = "the ST halted (double bus error): see run.log"
                self.record(f"run {name}", ok, out.splitlines()[-1] if out else "")
                if self.halted():
                    break
        finally:
            time.sleep(1)
            reader.terminate()
            reader.wait()
        if self.args.mode == "g" and self.programs() and self.passed:
            if self.args.exec:
                self.load_and_exec(Path(self.args.exec).name)
            self.check_menu_bar(bar, address)

    def load_and_exec(self, name):
        """In steps: the loaded program holds nearly all the free memory when
        the accessory keeps the menu bar."""
        for step, done in ((("load", name), "LOAD done"), (("exec",), "EXEC done"),
                           (("unload",), "UNLOAD done")):
            before = self.log.read_text(errors="replace").count(done)
            rc, out = self.cli("runner", *step)
            ok = rc == 0 and self.wait_log(done, self.args.run_timeout, before + 1)
            self.record(" ".join(step), ok, "" if ok else out)
            if not ok:
                break

    def start_during(self):
        """--during: that sidecart command, over and over, while a program
        runs. Its replies are not judged: the program's exit code is."""
        if not self.args.during:
            return None, None
        stop, argv, calls = threading.Event(), shlex.split(self.args.during), [0, 0]

        def loop():
            fault = ""
            while not stop.is_set():
                try:
                    rc, _ = self.cli(*argv)
                except Exception as err:  # one that never ended, say
                    fault = f", {err!r}"
                    break
                calls[0] += 1
                calls[1] += rc == 0
            self.record(f"during: {self.args.during}", calls[0] > 0 and not fault,
                        f"{calls[0]} calls, {calls[1]} answered ok{fault}")

        thread = threading.Thread(target=loop, daemon=True)
        thread.start()
        return stop, thread

    def programs(self):
        """(path, expected exit code) of each --run PROG[@N]."""
        out = []
        for arg in self.args.run or []:
            path, _, code = arg.partition("@")
            out.append((path, int(code) if code else 0))
        return out

    @property
    def passed(self):
        return bool(self.results) and all(ok for _, ok, _ in self.results)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--machine", choices=list(MACHINES) + list(EXTRA_MACHINES) + ["all"],
                    default="all")
    ap.add_argument("--run", action="append", metavar="PROG",
                    help="a .TOS/.PRG to run through the Runner, PROG@N to "
                    "expect exit code N (repeatable)")
    ap.add_argument("--run-timeout", type=int, default=120, metavar="SECONDS",
                    help="how long each --run program may take (default 120)")
    ap.add_argument("--during", metavar="COMMAND",
                    help='a sidecart command to repeat while each --run program '
                    'runs, e.g. "runner adv meminfo"')
    ap.add_argument("--mode", choices=["u", "g"], default="u",
                    help="u: let the countdown start the Runner (default); "
                    "g: press [G] on the menu")
    ap.add_argument("--auto", action="append", metavar="PROG",
                    help="with --mode g, a program for the card's AUTO folder "
                    "(copied as .PRG), which TOS runs from GEMDRIVE's C: "
                    "(repeatable)")
    ap.add_argument("--menu-keys", metavar="LETTERS",
                    help="with --mode g, keys to press on the menu before [G] "
                    "(n: the GEMDRIVE Runner off; r2.: [R], 2 and Return)")
    ap.add_argument("--desktop", type=lambda s: int(s, 16), metavar="MODE",
                    help="with --mode g and --run on a Falcon: the desktop starts in this "
                    "VsetMode mode, in hexadecimal (2A: 640 x 200, 16 colours; 6C: 768 wide, "
                    "true colour)")
    ap.add_argument("--exec", metavar="PROG",
                    help="with --mode g and --run: after them, runner load, exec and unload "
                    "this program")
    ap.add_argument("--reset", choices=["warm", "cold"],
                    help="reset the ST at the end and check it boots again")
    ap.add_argument("--memory-test", nargs="?", const="full", choices=["full", "key", "floppy"],
                    help="with --mode g: let TOS test the memory (TOS 2, 3 and 4), to its "
                    "end, until a key, or after a boot sector that calls GEMDOS")
    ap.add_argument("--no-build", action="store_true", help="skip mdfw build")
    ap.add_argument("--keep", type=int, default=0, metavar="SECONDS",
                    help="keep each run up this long after its checks")
    ap.add_argument("--timeout", type=int, default=600,
                    help="stop each Hatari after this long (seconds)")
    args = ap.parse_args()
    if (args.desktop or args.exec) and not (args.mode == "g" and args.run):
        ap.error("--desktop and --exec need --mode g and --run")
    if args.desktop and not args.machine.startswith("falcon"):
        ap.error("--desktop is for a Falcon")
    if args.memory_test:
        known = [m for m, (_, tos) in {**MACHINES, **EXTRA_MACHINES}.items()
                 if Path(tos).stem in MEMORY_TEST]
        if args.mode != "g" or args.machine not in known:
            ap.error("--memory-test goes with --mode g and --machine " + "/".join(known))

    if not args.no_build:
        build = subprocess.run(MDFW + ["build"], cwd=ROOT)
        if build.returncode != 0:
            return build.returncode
    machines = list(MACHINES) if args.machine == "all" else [args.machine]
    stamp = time.strftime("%Y%m%d-%H%M%S")
    runs = [Run(m, FIRST_PORT + i, args, stamp) for i, m in enumerate(machines)]
    threads = [threading.Thread(target=r.run) for r in runs]
    for t in threads:
        t.start()
        if os.environ.get("EMU_CHECK_ONE_BY_ONE"):
            t.join()
    for t in threads:
        t.join()

    print()
    for r in runs:
        print(f"{'PASS' if r.passed else 'FAIL'}  {r.machine:8} {r.work.relative_to(ROOT)}")
    return 0 if all(r.passed for r in runs) else 1


if __name__ == "__main__":
    sys.exit(main())
