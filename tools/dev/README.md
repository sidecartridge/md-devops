# Developer tools

Host-side tools for working on md-devops with the hardware attached: a SidecarTridge Multi-device
on an Atari ST, with a Raspberry Pi Debug Probe wired to the RP2040's SWD pins and to its debug UART
(GPIO 0/1). Python tools use the standard library only.

## Debug console: `console.py`

Captures the debug console of a `debug` build (921,600 baud) to `tools/dev/logs/console.log`, with
a timestamp on every line, and shows it in the terminal. Use it instead of a serial terminal such
as CoolTerm: only one program can open the port.

```bash
python3 tools/dev/console.py watch          # leave running in a terminal
```

`watch` finds the Debug Probe by its USB name (`--port` to choose another device), waits for it when
it is unplugged, and reopens it when it returns. While it runs, other commands read the log:

```bash
python3 tools/dev/console.py since-boot                     # everything since the last boot
python3 tools/dev/console.py since-boot --boot 2            # the boot before that
python3 tools/dev/console.py tail 100
python3 tools/dev/console.py grep 'PANIC|HardFault' --since-boot
python3 tools/dev/console.py wait 'GEMDRIVE folder .* ready' --timeout 30
```

`grep` and `wait` take Python regular expressions and exit with 3 when nothing matches. `wait` only
matches lines that arrive after it starts, so start it before the action that should print the
line. The log rotates to `console.log.1` at 32 MB.

The global settings print corrupt key bytes at boot, so macOS `grep` may treat the log as binary
and print nothing; use `console.py grep` or `grep -a`.

## Build, flash and verify: `flash.sh`

```bash
tools/dev/flash.sh debug                  # build, flash with picotool, check over SWD
tools/dev/flash.sh release --probe        # flash through the Debug Probe instead
tools/dev/flash.sh debug --build-only     # build only
tools/dev/flash.sh debug --src /tmp/src   # build a copy of rp/src (for example a patched linker script)
```

Builds out of tree in `tools/dev/builds/<type>`, incrementally: about 35 s the first time, a few
seconds after that. It does not touch `rp/build` or the submodules, and warns when a submodule is
not at the version `rp/build.sh` pins. The m68k image is not rebuilt: after changing
`target/atarist`, run `target/atarist/build.sh` first.

Every build carries a build ID: the git commit, `<sha7>`, or `<sha7>-dirty.<diff7>` when the tree
has uncommitted changes. The same tree always gives the same ID and a byte-identical binary. The
ID is stored in flash as the `release_build_id` string, and `rp.elf` is kept as
`tools/dev/builds/elf/<type>-<id>.elf` for resolving crash addresses later.

Flashing uses `picotool load -f -x`, which reboots the running firmware into BOOTSEL over USB; when
picotool cannot see the RP it falls back to the Debug Probe. Then `flash.sh` checks the result over
SWD with `swd.py`: the RP booted the ELF, its flash matches the ELF byte for byte, and it carries
the new build ID. On failure it exits with 1 and prints the console since the last boot.

## Debug probe: `swd.py`

The tools talk to the RP only through picotool, the Debug Probe and the console UART, never through
the firmware's own services (its HTTP server, for example), so they work with any microfirmware
built from this template and with a hung RP. Memory is read while the CPU keeps running.

```bash
python3 tools/dev/swd.py running tools/dev/builds/debug/rp.elf   # booted this firmware?
python3 tools/dev/swd.py verify tools/dev/builds/debug/rp.elf    # flash identical to the ELF?
python3 tools/dev/swd.py build-id                                # which build is on the RP?
python3 tools/dev/swd.py read 0x2003e0c0 8000 fb.bin             # dump memory
python3 tools/dev/swd.py program tools/dev/builds/debug/rp.elf   # flash through the probe
python3 tools/dev/swd.py reset                                   # restart the RP from its flash
python3 tools/dev/swd.py screen menu.png                         # the setup menu as the ST shows it
python3 tools/dev/swd.py shared                                  # sentinel, token, shared variables
python3 tools/dev/swd.py resume                                  # release cores a debugger left halted
python3 tools/dev/swd.py select short                            # press SELECT (short press)
python3 tools/dev/swd.py key g                                   # a keystroke, as if typed on the ST
python3 tools/dev/swd.py app countdown_stop                      # app command (countdown_restart too)
python3 tools/dev/swd.py inject 0x0001 0x0067 0                  # any protocol command
python3 tools/dev/swd.py sentinel DISPLAY_COMMAND_RESET          # reset an ST that shows the menu
python3 tools/dev/swd.py crash                                   # why did it last reboot?
python3 tools/dev/swd.py postmortem                              # halt, backtraces, resume
```

`screen` renders the 320×200 framebuffer at the top of the cartridge window as a PNG (scaled 2×,
`--scale`). It shows what the RP draws for the ST: the setup menu, not GEM or a running program.
`shared` prints the command sentinel, the random token and the shared variables, named after the
`*_SVAR_*` indexes in `rp/src/include`. Both take the window address from the ELF and the offsets
from `chandler.h`; without `--elf` they use the cached ELF whose build ID the RP carries, so flash
the build with `flash.sh` first.

A halted RP can still be read. Halting core 1 also pauses the RP2040's timer and watchdog, so after
a debugger halt run `resume`, which releases both cores; OpenOCD's own `resume` fails in a new
OpenOCD run.

`build-id` with no ELF tries the ELFs in `tools/dev/builds/elf`. OpenOCD is `$OPENOCD`, `openocd`
on `PATH`, or `../pico/openocd/src/openocd`; its scripts come from `$PICO_OPENOCD_PATH`, the
variable `.vscode/launch.json` uses. A command that fails on a momentary debug-port drop (common
while the firmware changes its clock early in boot) is retried. Close a VS Code debug session
first: only one program can use the probe.

`select` needs no firmware code: it forces the SELECT pin's input high through the RP2040's GPIO
input override for 300 ms (`short`) or `SELECT_LONG_RESET` + 1 s (`long`). A long press needs
`--force`, because in md-devops it erases the global settings, Wi-Fi included. `select release`
clears an override left behind.

`key`, `app` and `inject` need a `debug` build. They write a small mailbox in RAM
(`rp/src/include/devhooks.h`, found by its `devhooksMailbox` symbol) and wait for the main loop to
acknowledge it. `key` and `inject` queue a protocol command as if the ST had sent it, so the
firmware handles it through its normal path. `app NAME` runs the app command defined as
`DEVHOOKS_APP_<NAME>` in `rp/src/include` (md-devops: `countdown_stop`, `countdown_restart`). To
support them in another microfirmware, include `devhooks.h` in one file, call `devhooks_poll()` from
the main loop, and register app commands with `devhooks_setAppHandler()`.

`crash` explains the last reboot without stopping the RP: the watchdog reason and scratch
registers, and the breadcrumb the firmware decoded at boot when the ELF has it (md-devops keeps
`bootCause`, `bootPhase`, `bootPc`, `bootLr`, `bootSp` in RAM), with code addresses resolved to
source lines by `addr2line`.

`postmortem` halts the RP and prints both cores' backtraces, the registers, the watchdog registers
and the interesting variables through GDB (`$ARM_GDB_PATH/bin/arm-none-eabi-gdb`, as in
`.vscode/launch.json`), then resumes it; `--leave-halted` keeps it stopped for `swd.py resume`. It
takes a few seconds, so during a hang start it well inside the 8 s watchdog window. While the CPU
is halted the RP2040 pauses the timer and the watchdog, so a hang that is halted in its first
seconds reboots as `reboot` rather than `hang`: the stall mark that tells them apart needs five
one-second ticks after the last watchdog feed. The backtrace is the better evidence. Halting also
stops the cartridge bus, so the ST sees a dead cartridge until the RP resumes.

## Smoke test: `smoke.py`

```bash
python3 tools/dev/smoke.py --label debug --json smoke.json            # probe-driven, no prompts
python3 tools/dev/smoke.py --manual --entries 500                     # also the ST-side steps
python3 tools/dev/smoke.py --no-swd --manual                          # without the probe
```

Checks the device end to end: a 256 KB upload, download, rename and delete, a folder listing, the
Runner (when it is active), stopping the countdown and a SELECT press. It reads
`GET /api/v1/system/health` before and after each step and fails the step if the RP rebooted,
counted a crash or overran the ROM3 ring.

With the probe it stops the countdown, presses SELECT and reads the menu text and the firmware's
own `haltCountdown` flag, so only the cold boot, the `[G]` desktop and file copy, and switching the
ST to `[U]` still need a person (`--manual`; they are skipped otherwise). The mailbox commands need
a `debug` build. `--json` writes the results with the build ID and the console log since the last
boot.

## ST test programs on the device: `device_check.py`

```bash
tools/dev/device_check.py --run target/atarist/test/gemdos-io/dist/GDTEST.TOS --rounds 3
tools/dev/device_check.py --host 192.168.1.50 \
    --run target/atarist/test/io-stress/dist/IOSTRESS.TOS --during "runner adv meminfo"
tools/dev/device_check.py --host 127.0.0.1:8080 --no-swd --machine emumd-st --run ...   # EmuMD
```

Uploads each program to the card, runs it through the Runner and judges it with nobody watching
the ST: its exit code (the test programs exit with their number of failed checks), then its report
file (`<STEM>.LOG`) fetched from the card, then the health report before and after (a reboot, a
crash or a ROM3 overrun fails the step). The three debug channels are recorded for the whole run,
each in its own file: the HTTP debug stream (`debug.txt`), the probe's UART with the firmware's
`DPRINTF` console (`console.txt`, `debug` builds) and the Multi-device's USB CDC (`usbcdc.txt`).
The UART and USB CDC ports are found by their USB names (`--uart`, `--cdc` to give them, and
`--no-serial` for EmuMD, which has neither). When `console.py watch` already holds the UART, what
it logs during the run is copied instead. They explain a failure; they do not decide one. `--rounds N` runs the
programs N times in a row, `--during` repeats a sidecart command beside each one, as in
`emu_check.py`. `--check transfer` sends a file (4 MB, or `--transfer-mb N`) up and down and compares it byte for byte,
then cuts an upload off half way and checks nothing was left on the card; `--check reset-run` resets
the ST through the Runner and checks that `runner run` is refused (503) until the Runner is back,
then accepted. `--check wifi` makes the firmware leave the network, then point its gateway at an address
nothing answers (the `debug` build's `wifi_leave` and `wifi_fake_gateway`, over the probe), and
times how long the link supervisor takes to bring the API back each time, with the health report's
`rejoins` and `unreachable` counters. `--check sd-pull` asks you to pull the card while it reads
it without pause: the first answer must be 503 `no_sd_card`, not 500; then to put it back: the
listing must answer again, and with the Runner up GDTEST runs. `--check soak` runs the Runner's `load`, `exec` and `unload` `--soak-cycles` times
(20) over GDTEST, HELLODBG and CONTERM, and measures GEMDOS's largest free block with LOADTEST
before and after: it must not shrink. `--check locked` runs `HOLDOPEN.TOS`
(`target/atarist/test/hold-open`), which keeps `HOLD.TXT` open for about 15 s, and checks that a
download and a delete of it answer 409 meanwhile and work once it has closed (on the device only:
EmuMD's card keeps no locks). `--check cache`, on a Mega STE, ends programs with the cache left on
(`MSTESPD.TOS 16`), whose exit codes must arrive, and sends every byte value on the debug channel
(`DBGBYTES.TOS`, read by its `judge.py`): EmuMD cannot show either. `GDMORE.TOS` (`target/atarist/test/gemdos-more`) checks `Dgetpath`, `Fdatime` on its handle's
file only, and that what a program leaves open when it ends (files and a search) is closed: its
`Fdatime` checks need the device's card, which keeps dates. `CONTERM.TOS`
(`target/atarist/test/conterm`) fails when conterm's
bit 3 is still set after the setup menu, which made every key carry the shift state.

With the Debug Probe it names the machine from the `_MCH` cookie the ST publishes (shared variable
0); without it, `--machine`. Results go to `tools/dev/logs/device/<time>-<machine>/`
(`report.json`, each program's report, `debug.txt`); the exit code counts failed and skipped steps,
and a step not run is never a pass. The Runner must be started first (`[U]`, or `[G]` with the
GEMDRIVE Runner once `DEVOPS.ACC` has reported in). The same checks run against an EmuMD session
kept up with `emu_check.py --keep`, which serves the same API. Like `smoke.py`, it is this app's
own, not one of the portable tools. The running and judging is in `st_programs.py`.

## The gate on one machine: `device_gate.py`

```bash
tools/dev/device_gate.py --host 192.168.1.66            # [U] and [G], the full set
tools/dev/device_gate.py --host 192.168.1.66 --flash    # flash the debug build first
tools/dev/device_gate.py --flash-elf FILE               # flash one built before, without building
tools/dev/device_gate.py --modes g --quick              # [G] only, one round, no IOSTRESS
```

The release gate's device checks for the machine the cartridge is in, in one command. For each
mode it brings the device to the setup menu (restarting the RP over the probe when a mode is
running), starts the mode with `swd.py key`, and runs `device_check.py`: GDTEST, GDMORE,
LOADTEST, HELLODBG and CONTERM three rounds with the transfer and locked checks, IOSTRESS beside
`runner adv meminfo` (and, under `[G]`, beside `runner meminfo`), the Runner soak, on a
Mega STE the cache check, then reset-then-run. On a Falcon and a TT the programs run again after
`NOFLAG.TOS`, and on a Falcon `SCRMODE.TOS` goes through the screen modes, at the end also with
`[R]` at 2, which it then sets to 1, whatever it was. After a flash and between the modes it resets the ST itself:
the RP restarts first, and `swd.py sentinel` then puts a reset where the ST, still in the Runner or
the menu, looks for commands. Only an ST that does not report in within 90 s, as one that hangs, is
asked for with "RESET THE ST NOW". It does not wait for a
key but for the ST's report (`GET /api/v1/system/machine`), and stops the boot countdown over the
probe the moment it comes. One summary at the end, and `logs/device/gate-<time>.json` with every
check's report. Needs a `debug` build (the probe's key and countdown commands use its mailbox)
and the test programs built. This app's own, like `device_check.py`. Don't run `check.sh` at the same time:
it rebuilds the test programs, and a program deleted under the gate fails its step.

## The firmware in Hatari: `emu_check.py`, `mdfw.sh`

Without the hardware, EmuMD runs the firmware's own C code and cartridge in its fork of Hatari (see
`emu/README.md` for the set-up and what it does not show):

```bash
tools/dev/build_hatari_fork.sh                 # once, and after moving the emu/emumd pin
tools/dev/emu_check.py                         # build, boot ST / STE / Mega STE, PASS or FAIL
tools/dev/emu_check.py --machine ste --run target/atarist/test/gemdos-io/dist/GDTEST.TOS
tools/dev/mdfw.sh run --no-user-config         # EmuMD's mdfw with this project's Hatari
python3 tools/dev/md_settings.py FLASH --global -o OUT WIFI_MODE=1   # settings in a flash file
```

`emu_check.py` checks GEMDRIVE, the HTTP API (forwarded to `127.0.0.1:8080` and up), an upload, the Runner
(after the countdown, or from `DEVOPS.ACC` with `--mode g`), programs run through `sidecart.py`
(`--run PROG[@N]`), the desktop's menu bar after them with `--mode g` (in another screen mode with
`--desktop`; `--exec PROG` adds a program started with `load` and `exec`), `C:\AUTO` (`--auto`), keys on the menu (`--menu-keys n`), TOS's memory test after `[G]`
(`--memory-test`) and resets, and keeps each run's log, screenshot, debug
channel and card in `tools/dev/logs/emu/`. Like `smoke.py`, it tests the app itself, so it is the
one other tool here that uses the app's HTTP API. Use it first for logic and the ST side; the
device stays the sign-off.

Three faults only showed with more than one plain run. On a cold start TOS 2, 3 and 4 test the
memory after the cartridge has run, and TOS 4 erased DevOps's 16 KB on a Falcon: Hatari skips the
test unless `--mode g --memory-test` is given (`--memory-test key` ends it with a key;
`floppy` first runs a boot sector that calls GEMDOS). A program run again under `[U]` crashed as it
ended: give `--run PROG` three times. Runner commands sent while a program used files damaged them:
`--run target/atarist/test/io-stress/dist/IOSTRESS.TOS --during "runner adv meminfo"` repeats that
sidecart command while the program runs (`--run-timeout SECONDS` when that makes it slow).
`EMU_CHECK_HATARI_ARGS` gives Hatari more options: `--parse FILE` runs debugger commands, and a
breakpoint with `:trace :file` logs registers without stopping, which is how the write over the
Runner's saved return address was found (`b ($3706).l ! ($3706).l :trace :quiet :file who.ini`).
`--trace gemdos` cannot be used: Hatari takes the cartridge port for it.

## Before a merge: `check.sh`

```bash
tools/dev/check.sh            # everything below, about an hour
tools/dev/check.sh --quick    # the unit tests only, about a minute
EMU_CHECK_ONE_BY_ONE=1 tools/dev/check.sh   # one emulator at a time, on a busy computer
```

One command and one exit code (the number of steps that failed) for everything that needs no
device: the CLI's unit tests (`cli/test_sidecart.py`), the firmware's unit tests (`emu/tests`, see
its README), and the ST test programs in EmuMD: `LOADTEST.TOS` and `GDTEST.TOS` on an ST, an STE and
a Mega STE under `[U]` and `[G]` and on TOS 1.00 and 1.02, each more than once, both on a Falcon (with
`SCRMODE.TOS`, which changes the screen mode, also on a VGA monitor, and under `[G]` `LEAVEMOD.TOS`,
which ends in another one) and a TT, `[G]` with TOS testing
the memory on a Falcon, a Mega STE and a TT, the RAM an ST with 512 KB or 2 MB reports, every byte
value on the debug channel (`DBGBYTES.TOS`), and `IOSTRESS.TOS` with a Runner command repeated beside it. The full run rebuilds the cartridge and the test programs
first, so it needs Docker (`stcmd`) and EmuMD's Hatari, and leaves `target_firmware.h` with a new
build time, as every build does. Like `emu_check.py` and `smoke.py` it is this app's own, not one of
the portable tools. It also runs `LOADTEST.TOS` on a TT with TT RAM. What it cannot check is the
device's own: `smoke.py`.

## Other tools

- `measure_builds.sh` builds each build type out of tree with `-fstack-usage` and
  `-fcallgraph-info=su`, and reports the flash, RAM and heap numbers.
- `stackdepth.py` computes worst-case stack depth from those builds (static call edges only).
