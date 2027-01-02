# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

See also: `programming.md` (full shared-region table and budget rules), `README.md` (user-facing setup menu, GEMDRIVE/Runner usage, HTTP API, project internals), `AGENTS.md` (overlapping playbook + troubleshooting table).

## What this repo is

Template for a **Sidecartridge Multi-device microfirmware app** targeting Atari ST / STE / MegaST(E). Each "app" is a UF2 image that runs on a Raspberry Pi Pico (RP2040) plugged into the Multi-device cartridge slot, emulating a ROM cartridge for the Atari while also handling networking, SD card I/O, and config. Public build/usage docs are at <https://docs.sidecartridge.com/sidecartridge-multidevice/programming/>.

## Build

Top-level build is driven by `build.sh` in the repo root:

```bash
# <board_type> = pico | pico_w | sidecartos_16mb
# <build_type> = release | debug   (case-insensitive; both are CMake Release — see below)
# <app_uuid_key> = UUID4 identifying this app, must match desc/app.json
./build.sh pico_w release 123e4567-e89b-12d3-a456-426614174000
```

Required host environment:
- ARM GNU Toolchain 14.2 — export `PICO_TOOLCHAIN_PATH` to its `arm-none-eabi/bin` dir.
- `atarist-toolkit-docker` (`stcmd`) — needed for the m68k target. `stcmd` requires a PTY (`pty=true`).
- SDK paths (auto-set from the repo if unset): `PICO_SDK_PATH`, `PICO_EXTRAS_PATH`, `FATFS_SDK_PATH`.

Build flow (orchestrated by `build.sh`; every script stops at the first failed step):
1. Copies `version.txt` into `rp/` and `target/atarist/`.
2. Builds the Atari ST target (`target/atarist/build.sh`) via `stcmd make`. Enforces a **10 KB hard limit** on `BOOT.BIN` (the cartridge code budget — `CHANDLER_CARTRIDGE_CODE_SIZE` in `rp/src/include/chandler.h`, mirrored as `CARTRIDGE_CODE_SIZE` in `target/atarist/src/main.s`); a build that exceeds it aborts with `ERROR: cartridge code is N bytes; limit is 10240`. A separate copy (`FIRMWARE.IMG`) is then padded to 64 KB to fill the entire shared region, and `firmware.py` converts it into `rp/src/include/target_firmware.h` (a C byte array embedded in the RP firmware). `DEVOPS.ACC` goes the same way, byte for byte (`--byte_array`), into `rp/src/include/devops_acc.h`; the RP writes it to the GEMDRIVE folder when `[G]` starts with the GEMDRIVE Runner on (`runner_installAccessory`).
3. Builds the RP firmware (`rp/build.sh`): pins submodule versions (pico-sdk 2.2.0, pico-extras sdk-2.2.0, fatfs-sdk at a specific commit), empties `rp/build` and `rp/dist`, runs CMake, produces `rp/dist/rp-<board>.uf2` (`rp-<board>-debug.uf2` for debug). The FatFs configuration lives at `rp/src/ff/ffconf.h` and shadows the submodule's default via `target_include_directories(... BEFORE PRIVATE)` in `rp/src/CMakeLists.txt`, so the `fatfs-sdk` submodule stays pristine.
4. Computes MD5, renames to `dist/<APP_UUID>-<VERSION>.uf2`, and substitutes UUID/MD5/version into `dist/<APP_UUID>.json` from the `desc/app.json` template.

### Iterating on m68k-only changes
For pure Atari-side edits (`target/atarist/src/*.s`, `*.ld`, `Makefile`, `inc/*.s`) where you only want vasm/vlink syntax validation and the cartridge size check, run `target/atarist/build.sh` directly instead of the top-level script:

```bash
cd target/atarist && ./build.sh "$(pwd)" release
```

The top-level `./build.sh` also re-pins SDK submodules and rebuilds the full RP firmware (CMake configure + lwIP/cyw43/mbedtls + UF2), which is minutes of work for a m68k syntax check. The atarist script alone enforces the 10 KB `BOOT.BIN` cap and prints `Cartridge code: N / 10240 bytes` — exactly what the iteration loop needs. Reserve the top-level build for RP-side changes or both-sides changes.

### Build gotchas
- **Both build types are CMake `Release` (`-O3`, `NDEBUG`).** `release` sets `DEBUG_MODE=0`; `debug` sets `DEBUG_MODE=1`, which only adds `DPRINTF` traces on the UART console (GPIO 0/1, **921,600 baud**; at the SDK's 115,200 the boot traces delayed the cartridge enough that a power-cycled ST booted into GEM). `DEBUG_BUFFERED_CONSOLE` in `rp/src/include/debug.h` (default 1) queues `DPRINTF` text in a 4 KB RAM ring sent by the UART transmit interrupt, so traces no longer stall the firmware; set it to 0 for the blocking console when chasing a hang, since text still queued when the firmware hangs is lost. Up to v1.0.1beta every build was `MinSizeRel`, because `Release` broke at runtime. **v1.1.0 ships `Release`**: both types pass the hardware gate — smoke, 4 MB transfers, aborted clients, and forced panic / HardFault / watchdog recovery. `RP_CMAKE_BUILD_TYPE=MinSizeRel` overrides only the CMake type, to compare against that configuration; it warns loudly, no workflow sets it, and it is comparison-only. A fixed `RELEASE_DATE` in the environment (`YYYY-MM-DD [HH:MM:SS]`) makes two builds of one commit byte-identical: it dates the RP build and, through `target/atarist/build.sh`, the cartridge header, which otherwise takes the clock's date.
- `rp.elf` keeps its symbols (no `--strip-all`); the flashed image is the same either way. In VS Code, pick the `release` or `debug` variant from `.vscode/cmake-variants.yaml`, which sets `DEBUG_MODE` and the development UUID.
- `CHARACTER_GAP_MS` must remain defined (700) in `rp/src/include/blink.h` — removing it breaks the RP build.
- Harmless VASM warnings during the m68k build (`target data type overflow`, `trailing garbage after option -D`) can be ignored.
- VASM/`stcmd` errors like `the input device is not a TTY` mean `stcmd` was invoked without a PTY. `target/atarist/build.sh` already exports `STCMD_NO_TTY=1` for every `stcmd` call it makes; you only need to export it yourself if invoking `stcmd` directly from a non-TTY context (CI, sub-shells, build wrappers). Without it the m68k build can fail silently and the previous `BOOT.BIN` survives — leading to a working RP firmware that displays garbage on the ST because `target_firmware.h` is stale.

### CI / release
- `.github/workflows/build.yml` runs the CLI's and the firmware's unit tests (job `tests`: the host build, with `libslirp-dev` and `libglib2.0-dev`, the `emu/emumd` submodule and pico-sdk's lwIP; no ARM toolchain or Docker), and builds `pico_w` `release` and `debug` on PR with ARM GNU Toolchain 14.2.rel1, writes a size report to the job summary (`.github/scripts/firmware_size_report.py`) and uploads the firmware with `rp.elf` and its map.
- `.github/workflows/release.yml` triggers on `v*` tags: builds `release`, attaches UF2 + JSON (plus `rp.elf` and its map) to the GitHub Release, uploads UF2 + JSON to `s3://atarist.sidecartridge.com/`; the JSON's `binary` (`desc/app.json`) points to the GitHub Release's UF2, not to S3's.
- `make tag` tags HEAD with the contents of `version.txt` and pushes the tag (which triggers release).
- `upload_s3.sh <file>` is a manual one-off uploader; needs `AWS_ACCESS_KEY_ID` / `AWS_SECRET_ACCESS_KEY`.

### Tests
The firmware is verified in three places: **unit tests on this computer** (`emu/tests`) for the rules and handlers of its C code, **in Hatari with EmuMD** for GEMDRIVE, the Runner, the menu, the HTTP API and the ST side, and **on the device** for the bus, timing, USB, the radio and sign-off. `tools/dev/check.sh` runs everything that needs no device and exits with the number of steps that failed: run it before a merge (`--quick` is the unit tests alone, about a minute; all of it is about an hour and needs Docker and EmuMD's Hatari). **A fix comes with the check that fails without it**: a `CHECK` in `emu/tests` for C code, a check in `LOADTEST.TOS` or `GDTEST.TOS` for the ST side. The host CLI (`cli/sidecart.py`, a stdlib-only client for the HTTP API in `docs/api.md`) has unit tests against an in-process fake server. CI runs both sets on every PR (the `tests` job), not the ST test programs, which need Hatari and a TOS image:

```bash
python3 -m unittest cli/test_sidecart.py           # all (~50 s)
python3 -m unittest cli.test_sidecart.PingTests    # one class (or .PingTests.<test_name>)
emu/tests/run.py                                   # the firmware's unit tests (builds it for this computer first)
emu/tests/run.py --no-build gemdrive               # one of them, with build/mdfw as it is
```

**Unit tests** (`emu/tests`, see its README). Each `test_*.c` `#include`s one firmware source, so it reaches that file's statics, and is linked with the rest of the firmware as EmuMD builds it for this computer; no Hatari, no TOS image. `unit.h` has the checks and `unit_power_on()` (blank flash, an empty folder as the card); the test's first comment names the sources it includes (`UNITS:`). They cover GEMDRIVE's handlers (with the ST's payloads), the HTTP API a whole request at a time against `docs/api.md` (`test_api.c`, with lwIP's calls replaced at the server's edge), the HTTP server's parsing and path rules, the command parser and its resend guard, the menu's address check, the Runner's meminfo state, the settings, the debug ring and the SD card's presence logic (device-only code, on a faked driver). `--override DIR` runs a test against the sources in `DIR`, to see it fail on an older version. `run.py` uses internals of EmuMD's `mdfw`, so run it after moving the pin, and not while `emu_check.py` builds. The m68k side is not reachable from them: that is what the ST test programs are for.

**EmuMD** (submodule `emu/emumd`, see `emu/README.md`) builds the firmware's own C code for this computer and runs it in its fork of Hatari with a Multi-device on the cartridge port, a folder as the microSD card, and the firmware's Wi-Fi through this computer's network. `tools/dev/build_hatari_fork.sh` once (and after moving the pin), then `tools/dev/emu_check.py` builds the plugin, boots an ST (TOS 1.04), an STE (1.62) and a Mega STE (2.06) and checks GEMDRIVE, the HTTP API (forwarded to `127.0.0.1:8080` and up), the Runner, `--run PROG` through `sidecart.py`, `--mode g` and `--reset warm|cold`, keeping each run's `run.log`, `screen.png`, `debug.txt` and card in `tools/dev/logs/emu/`. A PASS is milestones only: look at the screenshot. `target/atarist/test/gemdos-io/` builds `GDTEST.TOS`, the GEMDOS read and seek checks (exit code = failures, report in `GDTEST.LOG`). `target/atarist/test/io-stress/` builds `IOSTRESS.TOS`, which writes a file, reads it back and compares, for `emu_check.py --run IOSTRESS.TOS --during "runner adv meminfo"` (a sidecart command repeated while the program runs; `--run-timeout` for slow ones). `target/atarist/test/loader/` builds `LOADTEST.TOS`, which writes small programs (absolute, truncated, too big, with over 64 KB of text, of data after the fixups or of fixup table) and starts them, also with no memory left; `target/atarist/test/irq-off/` builds `IRQOFF.TOS`, which keeps interrupts off so the hook's commands time out. `gemdos-more/` builds `GDMORE.TOS` (`Dgetpath`, `Fdatime` on its handle's file, and files and searches closed when a program ends; its `Fdatime` checks need the device's card), `conterm/` `CONTERM.TOS` (fails when conterm's bit 3 is left set after the menu), `hold-open/` `HOLDOPEN.TOS` (keeps a file open for `device_check.py --check locked`), `debug-bytes/` `DBGBYTES.TOS` (every value on the debug channel in both forms; `judge.py` there reads the captured `debug.txt`), `screen-modes/` `SCRMODE.TOS` (a Falcon's TOS sets modes of every size and GEMDRIVE survives them; `LEAVEMOD.TOS`, beside it, ends in another mode) and `mste-speed/` `MSTESPD.TOS` (a Mega STE's speed and cache: `8` for an STE's timing). A crash that needs several launches shows with `--run` given three times. `EMU_CHECK_HATARI_ARGS` passes Hatari more options, such as `--parse FILE` with debugger breakpoints (`--trace gemdos` cannot be used: it takes the cartridge port). `tools/dev/mdfw.sh build|run` is EmuMD's `mdfw` with this project's Hatari; `tools/dev/md_settings.py` edits settings in a flash file (`--global WIFI_MODE=1` makes the firmware join EmuMD's network). EmuMD gotchas: never `--harddrive` (Hatari takes the first 1 KB of the cartridge); `-O` paths absolute; Hatari ignores SIGTERM, so a leftover keeps its forwarded port (quit it through its command FIFO or kill its process group); headless runs stop at 500 frames unless `--frames`; always `--no-user-config`; the health report's heap and stack figures are zeros and USB is never attached there; it times nothing. Stand-ins in `emu/standins.c` are for hardware only.

Host-side developer tools live in `tools/dev/` (see its README). `tools/dev/console.py watch` captures the debug console to `tools/dev/logs/console.log`; read it with `console.py since-boot`, `grep` or `wait` instead of asking for a pasted log. `tools/dev/flash.sh <release|debug>` builds out of tree, flashes, and checks over SWD that the RP booted it and carries the new build ID (`<sha7>` or `<sha7>-dirty.<diff7>`, generated on every build by `rp/src/build_id.cmake`). The tools reach the RP only through picotool, the Debug Probe (`tools/dev/swd.py`) and the console, never through firmware services such as the HTTP server, so they stay portable to other microfirmwares; `smoke.py`, `emu_check.py`, `check.sh`, `device_check.py` and `device_gate.py` test the app itself, so they use its HTTP API and are this app's own. `tools/dev/swd.py` also reads the menu (`screen`, `text`), the shared variables and a crash report over SWD, restarts the RP (`reset`), and drives keys and app commands; it can press SELECT too, but **never on Diego's device**: a press left held after an OpenOCD error once put it in factory mode, so SELECT is only ever pressed by him. `tools/dev/smoke.py` is the end-to-end hardware check. **Device checks run themselves:** `device_check.py` runs ST test programs on the device and judges them from their exit codes, their report files and the health report, keeping the HTTP debug stream, the probe's UART console and USB CDC for each run; `--check transfer|wifi|sd-pull|locked|soak|cache|reset-run` add the other checks. `device_gate.py` runs the release gate's set on the machine the cartridge is in, `[U]` then `[G]`, and resets the ST itself over the probe; it asks for a reset only when the ST does not answer to that. Test on the Mega STE with TOS 1.62 for an STE (it reports `_MCH` 0x00010000) and on a Mega ST for an ST with the same TOS; the machine and TOS of every run come from `GET /api/v1/system/machine`.

### Independent check

Every branch that changes the firmware, the cartridge code, the HTTP API, the CLI or the tools that judge results (`tools/dev`, `emu/tests`, `target/atarist/test`) is checked by someone who did not write it, before it is offered to Diego for merging. Text-only changes don't need it.

- A new agent, never a fork, gets only the goal, the acceptance, the diff, the list of blind spots below and a frozen clean copy of the tree, with the submodules and EmuMD's Hatari already built. It has a folder of its own and a limit of 30 minutes. It is not told the author's conclusions, results or suspicions, and does not read the planning notes.
- It runs the unit tests, the CLI tests and the EmuMD machines the change touches, puts faults into its copy to see whether the tests notice, and compares the documents with the code. The author runs the full `tools/dev/check.sh`; the agent is told so, without the result, and can ask for a machine that was left out.
- It changes nothing in this repository and uses no secrets, commits, pushes, workflow runs, board or probe. Before an EmuMD run it waits until nothing listens on port 8080 and up.
- Each finding has a file, a line and the steps that show it, sorted into "must fix" and "small". It lists what it could not check. "Nothing found" is a valid result.
- The author reproduces a finding before fixing it, and someone else confirms the fix. One round, a second only for fixes. Diego gets the verdict as written, with any disagreement and why, and decides.
- **Blind spots:** EmuMD does not show bus timing, USB, the radio, how a real SD card behaves, or the heap and stack figures, and it skips TOS's memory test unless `emu_check.py --memory-test` asks for it. Each one the change touches becomes a device check before the release.

## Architecture

The firmware is a **two-target build**: m68k assembly that runs on the Atari ST is compiled into a ROM image, embedded as a C array inside the RP2040 firmware, and served back to the Atari over the cartridge bus that the RP2040 emulates via PIO + DMA.

### Atari ST side (`target/atarist/`)
- `src/main.s` — m68k cartridge boot + dispatch + terminal. Lives at `$FA0000` in the ST address space (ROM4 cartridge region). Defines the cartridge header (`CA_MAGIC`, `CA_INIT`, …), command magic numbers, and the shared-variable layout used to talk to the RP2040.
- `src/devops.ld` — absolute layout of the cartridge image. The 10 KB budget (`CARTRIDGE_CODE_SIZE = $2800`) is split: `main.s` at `$0000` (2 KB), `gemdrive.s` at `$0800` (5 KB), `runner.s` at `$1C00` (3 KB). `main.s` mirrors the last two as `GEMDRIVE_BLOB` / `RUNNER_BLOB`. The Runner's part is the full one (10 bytes free in v1.2.2; `main.s` and `gemdrive.s` have over 150 each): before shrinking code, give it room by moving its start down, in `devops.ld`, `main.s` and `runner.s`. The build stops when any part is over.
- `src/gemdrive.s` — GEMDOS trap-#1 hooks + protocol blob. `gemdrive_install` copies `GEMDRIVE_BLOB_SIZE` bytes into RAM (default `screen_base - 16 KB`; on a Falcon below the largest screen, `GEMDRIVE_FALCON_SCREEN_BYTES` in `gemdrive.h`, because its TOS needs the memory under the screen to change the mode, unless `[R]` says otherwise) once the user commits a mode, so the resident code survives cartridge teardown, and takes that 16 KB zone out of GEMDOS's free memory. Under `[G]` on a Falcon it also raises `_membot` above the zone: on a cold start TOS 4 tests the memory after the cartridge has run, from `_membot` to the screen, and would erase it (TOS 2 and 3 stop at `_memtop`). A "reset-resident" page in the gap above the blob, which TOS calls after the test and before the hard disks, puts it back; no GEMDOS call can mark that moment, because a floppy's boot sector may make one before the test. A call GEMDRIVE passes on reaches TOS with every register as it came; one it takes costs the caller's stack 4 bytes and runs on GEMDRIVE's own stack at the top of the zone.
- `src/runner.s` — Runner foreground loop; self-relocates at `runner_entry` to just above the GEMDRIVE blob inside the same protected 16 KB region (`RUNNER_ABOVE_GEMDRIVE_OFFSET`). Under `[U]` it leaves TOS's boot stack for one of its own in that region (`RUNNER_STACK_TOP_OFFSET`, 3 KB, under GEMDRIVE's 4 KB at the top): TOS saves the caller of `Pexec` on the caller's stack, and the boot stack is the one TOS gives every program for its interrupts, so the Runner's saved registers were overwritten while a program ran. Its interrupt hook serves reset at once, and its commands that send (`meminfo`, `load`, `jump`) only when the interrupt did not land on GEMDRIVE's stack and the hold byte (region + `RUNNER_HOLD_OFFSET`, in the gap below the Runner blob) is clear: both would send with the same token. The Runner's loop (`runner_report`) and `DEVOPS.ACC` set that byte around their reports; the accessory only once the region is taken from TOS.
- Dispatch: the RP writes `CMD_START = 4` ([G] with the GEMDRIVE Runner off), `CMD_START_RUNNER = 5` ([U]) or `CMD_START_TSR = 6` ([G] with the GEMDRIVE Runner on, the default; `[N]` toggles the `GEMDRIVE_RUNNER` setting) to the cartridge sentinel; the m68k's vsync-polled `check_commands` dispatches to `rom_function` / `runner_function` / `tsr_function`, all of which `jsr gemdrive_install` first. `tsr_function` calls `RUNNER_BLOB` with the sentinel value still in `d6`; with `CMD_START_TSR` the Runner installs its interrupt hook, sends HELLO and returns, and TOS boots on to the desktop.
- `src/devops_acc.s` — `DEVOPS.ACC`, the GEMDRIVE Runner's desk accessory (TSR mode in the code). Not part of the cartridge image and not bound by its budget: an ordinary TOS executable (`vasm -Ftos`) built by the same Makefile into `dist/`. It polls the sentinel from an AES timer and serves the foreground Runner commands (`run`, `load`, `exec`, `unload`, `cd`) with the Runner's report codes, plus `RUNNER_CMD_DONE_ACC_HELLO` when GEM starts it. Its trace lines go to the debug-capture window, not the screen. Around a program it keeps the pixels of the desktop's menu bar, which GEM cannot be asked to draw again: the bytes of a row come from line A, and a strip over 3,200 bytes (a Falcon's and a TT's wide modes) gets memory of its own when the accessory starts, because a loaded program later holds nearly all there is. On a Falcon it also puts back the desktop's mode, which Getrez does not know. Its Desk menu entry opens a status alert (cwd, last command and result).
- Adding more m68k modules: add a new `.text_<name>` section in `devops.ld`, mirror the offset with an `equ (ROM4_ADDR + $????)` in `main.s`, add the `.o` target to `target/atarist/Makefile`, and account for it in the 10 KB budget.
- Built via `stcmd make release` (m68k assembler in Docker); the cartridge image (header + all `.text_*` sections) must fit in 10 KB. A 64 KB padded copy is then converted to `target_firmware.h` for inclusion in the RP build.

### Shared 64 KB cartridge region
The Atari ST sees a 64 KB window at `$FA0000`–`$FAFFFF` (mirrored RP-side at `0x20030000`). This is the **single source of truth** for any cross-target data layout — both sides derive every offset symbolically from constants in `rp/src/include/chandler.h` (RP-side) and `target/atarist/src/main.s` (m68k side). **Apps must never hard-code an address inside this region** — always reference the named offset/symbol.

| Offset | Symbol | Size | Purpose |
| --- | --- | --- | --- |
| `$FA0000` | cartridge image | 10 KB | m68k header + all `.text_*` sections (hard limit) |
| `$FA2800` | `CMD_MAGIC_SENTINEL` | 4 B | m68k polls here for NOP/RESET/command words |
| `$FA2804` | `RANDOM_TOKEN`, `RANDOM_TOKEN_SEED`, 60 × 4 B indexed shared variables | ~768 B | fixed-offset metadata block (first 512 B until `$FA2B00`) |
| `$FA2B00` | `APP_FREE` | ~46 KB | contiguous arena for app buffers |
| `$FA8B00` | `ROM4_OFFSET` | 1 KB | rom4 area inside `APP_FREE`: written over HTTP (`/api/v1/rom4`), read by ST programs, found through shared variables 20–22 (`rp/src/include/rom4.h`) |
| `$FAE0C0` | `FRAMEBUFFER` | 8000 B | 320×200 monochrome framebuffer; sits at the top of the region so an overrun walks off the end of the 64 KB window instead of corrupting the metadata block |

See `programming.md` for the full table and budget rules.

### RP2040 side (`rp/src/`)
- `main.c` — only sets clock/voltage, calls `gconfig_init` (global config) then `aconfig_init` (per-app config), and hands off to `emul_start()`. If config init fails, or SELECT is held at power-on, it jumps to the **Booster** app via `reset_jump_to_booster()`. **Don't add features to `main.c`** — put them in `emul.c` or a new module.
- `emul.c` / `emul.h` — the application's main loop and entry point. This is where to add new features.
- `romemul.c` / `romemul.pio` — PIO programs and the runtime that emulates the cartridge ROM/RAM bus to the Atari (driven by `READ_*` / `WRITE_*` GPIOs defined in `include/constants.h`).
- `gconfig.c` / `aconfig.c` — global vs per-app configuration stored in dedicated flash sectors, on top of `settings/` (a key-value store).
- **ST → RP command path.** The m68k sends commands by *reading* ROM3 addresses (`ROMCMD_START_ADDR = $FB0000` in `main.s`, through the `inc/sidecart_macros.s` macros). `commemul.c` / `commemul.pio` sample those reads into a DMA ring; `chandler_loop()` (called from the main loop) parses them into `tprotocol` frames and hands each to every callback registered with `chandler_addCB` — `term_command_cb` (menu, `emul.c`), `gemdrive_command_cb` (`gemdrive.c`), `runner_command_cb` (`runner.c`). The RP answers by writing the shared region and the random token the m68k polls. `romemul` serves ROM4 reads; `commemul` only ingests ROM3.
- `http_server.c` — the REST API (`docs/api.md`) that `cli/sidecart.py` drives: GEMDRIVE files and folders, Runner, health, the machine and its TOS (`system/machine`, from the ST's `GEMDRIVE_CMD_TOS` after HELLO), debug log.
- `debugcap.c`, `usbcdc.c` — debug bytes from ST programs: a read of `$FBFC00 + 2 * c` emits byte `c`, and so does the older `$FBFF00 + c`, which loses bit 0 on a Mega STE with its cache on and on a 68030 (the same ROM3 capture, filtered by `chandler`, only once a mode is committed) into a multi-consumer ring drained to USB CDC and the HTTP debug endpoint (`debugcap.h` has the ABI).
- `network.c` — Wi-Fi (CYW43, lwIP poll mode). The radio never sleeps: `PARAM_WIFI_POWER` is deliberately ignored and `CYW43_NONE_PM` is re-applied after every bring-up, because the driver puts its own default back on each STA re-enable. `network_superviseLink()` runs from the main loop and rejoins on its own after a link loss, backing off 5 s to 60 s; it also probes the default gateway by ARP every 60 s, because both `cyw43_tcpip_link_status()` and `cyw43_wifi_link_status()` can report a healthy link when the radio has left the network.
- `lwipopts.h` — the pool sizes carry the measurement that justifies them. `TCP_MSL` is 10 s, not lwIP's 60, because the server closes every connection and a 2-minute TIME_WAIT kept the pcb pool permanently full.
- `sdcard.c`, `hw_config.c` — FatFs over SPI/SDIO via the bundled `fatfs-sdk`.
- `display.c`, `display_term.c`, `term.c`, `u8g2/` — terminal-style display rendered into the Atari framebuffer at `$FAE0C0` and/or a local OLED.
- `blink.c`, `select.c`, `reset.c`, `tprotocol.c` — LED Morse status, SELECT-button handling, soft reset/jump-to-booster, transport protocol primitives.
- `health.c` — watchdog (8 s), crash and hang reboots with the reason kept in watchdog scratch registers 0-3, crash-loop guard, stack and heap high-water marks. Reported by `GET /api/v1/system/health` and shown on the second row of the menu (`Recovered: hang in main_loop x2`). `sd_timeouts.c` overrides fatfs-sdk's weak SD timeout table so a failing card cannot outlast the watchdog.
- **`FF_FS_LOCK` is 28** (`rp/src/ff/ffconf.h`), not the default 8: it counts open files *and* open non-root directories, shared between GEMDRIVE (8 files + 16 searches) and the HTTP server (2 connections × a `FIL` and a `DIR`). `FR_TOO_MANY_OPEN_FILES` maps to GEMDOS `ENHNDL` and HTTP `503 too_many_open_files`.
- **The SD card is remounted automatically.** It is only mounted at boot, so a pulled card used to stay dead until a reset: with card-detect disabled nothing marks the drive uninitialised, and FatFs will not re-init a volume that is still registered. `sdcard_pollRemount()` reads sector 0 every 2 s to notice a pull (FatFs itself keeps serving from cache and reports no error), then `deinit()`s the card and re-mounts. While no card is mounted every SD endpoint answers `503 no_sd_card` and the menu refuses `[G]` and `[U]`.

### Memory layout (`rp/src/memmap_rp.ld`)
The RP2040's 2 MB flash is sliced into named regions, and code is responsible for not stomping on them:

| Region | Origin | Length | Purpose |
| --- | --- | --- | --- |
| `FLASH` | `0x10000000` | 1024 K | App code |
| `ROM_TEMP` | `0x10100000` | 128 K | Scratch area for loaded ROMs |
| `BOOSTER_APP_FLASH` | `0x10120000` | 768 K | Reserved for the Booster app (do not write from this app) |
| `CONFIG_FLASH` | `0x101E0000` | 120 K | 30 sectors of per-app config |
| `GLOBAL_LOOKUP_FLASH` | `0x101FE000` | 4 K | UUID → config-sector lookup |
| `GLOBAL_CONFIG_FLASH` | `0x101FF000` | 4 K | Global config |
| `RAM` | `0x20000000` | 192 K | Normal RAM (the upper 64 K was reclaimed in v1.1) |
| `ROM_IN_RAM` | `0x20030000` | 64 K | The cartridge window the ST sees at `$FA0000` |
| `SCRATCH_X` / `SCRATCH_Y` | `0x20040000` / `0x20041000` | 4 K each | Core-local scratch |

The cartridge-command DMA ring (`commRing`, 8 KB, `commemul.c`) is first in `RAM`, in its own `.comm_ring` section: the DMA wraps on its size, so it must start on an 8 KB boundary, and placed in `.bss` it went wherever `.data` ended, rounded up, so a few hundred bytes of RAM-resident code (`__not_in_flash_func`) could cost 8 KB of heap. The RAM vector table follows it at `0x20002000`.

Core 0's stack is 16 KB at the top of `RAM` (`__StackTop = 0x20030000`), guarded by the MPU
(`PICO_USE_STACK_GUARDS`), and the link fails if the heap floor and the stack would collide — three
`ASSERT`s in `memmap_rp.ld`. Measured stack peak across the v1.1 work is about 3.3 KB.

The build assumes Core 0 owns flash writes (`PICO_FLASH_ASSUME_CORE0_SAFE=1`). The PIO bus emulation runs hot — Core 0 also overclocks to 225 MHz at `VREG_VOLTAGE_1_10`.

### App identity
`CURRENT_APP_UUID_KEY` (set from the `APP_UUID_KEY` env var at CMake time, with a placeholder default) is the app's UUID4. It must match the `uuid` field in `desc/app.json` and is used as the key into `GLOBAL_LOOKUP_FLASH` to find this app's config sector. Mismatch → app jumps to Booster.

## Editing guardrails

- **Never modify** `pico-sdk/`, `pico-extras/`, `fatfs-sdk/` or `emu/emumd/` — they are git submodules pinned to specific upstream revisions, and the build re-pins them on every run. To change FatFs configuration, edit `rp/src/ff/ffconf.h` (project-owned override); the include path is set up so this file wins over the submodule's default.
- Don't touch `main.c` for feature work — start in `emul.c`. The one exception is the check for SELECT held at power-on, which jumps to the Booster before any settings are read, so the way out works however broken this app's settings or start-up are; `emul.c` runs too late for that.
- **The watchdog fires after 8 s without `health_feed()`.** It is fed only in the main loop, `emul_pollTick`, the Wi-Fi connect loop, the HTTP spin-waits and two slow boot steps. Any new loop or blocking call that can run longer must feed it and set a `health_setPhase()`; don't feed it anywhere else, or a real hang there goes unnoticed.
- `panic()` goes to `health_panic` (`PICO_PANIC_FUNCTION`), and the HardFault vector is replaced at boot. Both reboot the RP. Don't call `watchdog_reboot` or jump to Booster without going through `reset.c` / `reset.h`, which record the reason and stop the watchdog.
- **Never name an epic, story, iteration or task in anything that is committed** — comments, documentation, changelog, commit messages, PR descriptions. The planning notes live in `docs/epics/`, which is gitignored, so `EPIC-14 STORY-02` tells a reader of this repository nothing and cannot be looked up. Write what the code does and why instead: *"the driver re-applies its own default on every STA re-enable"*, not *"see EPIC-14 STORY-02"*. Check with `git grep -IiE "EPIC-|STORY-|\bepics?\b|\bstor(y|ies)\b"` before tagging a release.
- **Keep cartridge-window and flash addresses in `uintptr_t`**, never `uint32_t` or `unsigned int`: the EmuMD build is 64-bit and fails on a cast that cuts a pointer (`-Werror=pointer-to-int-cast`). `uintptr_t` is 32 bits on the RP2040, so the device's code does not change. ARM-only code goes behind `#if defined(__arm__)` (not `__ARM_ARCH`, which Apple silicon defines too).
- Match the existing C style (clang-format config in `.clang-format`, exposed as the `clang-format` CMake target when the binary is on `PATH`; clang-tidy config in `.clang-tidy`, used by editors, not by the build).
- **On a Mega STE, m68k code that talks to the cartridge needs the cache off.** The cache answers reads of the cartridge from copies it made before, so with bit 0 of `$FFFF8E21` set a command can be lost and its answer never seen. main.s turns it off at boot and publishes the `_MCH` cookie in shared variable 0 (`CHANDLER_HARDWARE_TYPE` / `SHARED_VARIABLE_HARDWARE_TYPE`); GEMDRIVE's dispatch, the Runner's hook and DEVOPS.ACC check it, turn the cache off around their own traffic and put the caller's setting back. Touch the register only when that variable says Mega STE: no other machine has it, and writing it is a bus error.
- **On a 68030 (Falcon, TT), a command needs the cartridge read as "cache inhibit".** Otherwise bit 0 of every word is lost, even with the data cache off, and with it on whole reads go missing. TOS marks the page so in its MMU table, but the senders don't rely on it: `cartridge_guard` (`inc/sidecart_functions.s`) sets TT0 for the length of each command, and every poll of the sentinel empties the data cache first (`clear_caches`). DEVOPS.ACC does the same from its `cache_off` / `cache_back`, through Supexec, because it sends in user mode. Only for `_CPU` 30: PMOVE crashes on a 68040 or 68060. `target/atarist/test/no-flag/` builds `NOFLAG.TOS`, which clears TOS's mark until a reset: on the device, run it first and the other test programs after it, under `[U]` and `[G]` (`device_check.py --run NOFLAG.TOS@0 --run LOADTEST.TOS@0`; `device_gate.py` does it). `CACHEON.TOS`, built beside it, leaves the data cache on as well, and clears the mark on the cartridge's pages only: on TOS's whole page the hardware registers would be cached too. It is not in the gate, because it may hang the machine. EmuMD does not lose the bit.
- **m68k modules `gemdrive.s` and `runner.s` MUST be 100% relocatable and self-contained.** They cannot rely on any cross-module symbol from `main.o` or each other. Concretely:
  - **No `xref` / `xdef`.** Every macro and helper they call must be defined inside the same assembly unit. The protocol macros live in `inc/sidecart_macros.s` and `bsr.w` into functions defined in `inc/sidecart_functions.s`; both files are `include`'d verbatim at the top/bottom of each module so the bsr's resolve to a private local copy. vasm doesn't export plain labels so vlink doesn't see duplicates between main.o, gemdrive.o, and runner.o.
  - **No `jsr` / `jmp` to outside-module symbols.** Both instructions emit absolute addresses, which freezes the call site to a specific runtime address — incompatible with relocation. Use `bsr` / `bra` (PC-relative) for all intra-module control flow. The allowed exceptions are the entry points from `main.s` into the blobs: the `jmp` from `check_commands`' dispatch (`jmp RUNNER_BLOB`, `jmp GEMDRIVE_BLOB+4`) and the `jsr RUNNER_BLOB` from `tsr_function`, with which `[G]` sets up the GEMDRIVE Runner (the Runner returns instead of polling when `d6` holds the sentinel that dispatched it); any future `jsr`/`jmp` to a non-local symbol from inside `gemdrive.s` or `runner.s` requires explicit user approval.

---

## Working style

These behavioral guidelines bias toward caution over speed. For trivial tasks, use judgment.

### 1. Think before coding

Before implementing:
- State your assumptions explicitly. If uncertain, ask.
- If multiple interpretations exist, present them — don't pick silently.
- If a simpler approach exists, say so. Push back when warranted.
- If something is unclear, stop. Name what's confusing. Ask.

### 2. Simplicity first

Minimum code that solves the problem. Nothing speculative.
- No features beyond what was asked.
- No abstractions for single-use code.
- No "flexibility" or "configurability" that wasn't requested.
- No error handling for impossible scenarios.
- If you write 200 lines and it could be 50, rewrite it.

Ask: "Would a senior engineer say this is overcomplicated?" If yes, simplify.

### 3. Surgical changes

Touch only what you must. Clean up only your own mess.
- Don't "improve" adjacent code, comments, or formatting.
- Don't refactor things that aren't broken.
- Match existing style, even if you'd do it differently.
- If you notice unrelated dead code, mention it — don't delete it.
- When your changes orphan an import/variable/function, remove it. Don't remove pre-existing dead code unless asked.

The test: every changed line should trace directly to the user's request.

### 4. Goal-driven execution

Define success criteria. Loop until verified.
- "Add validation" → "Write tests for invalid inputs, then make them pass"
- "Fix the bug" → "Write a test that reproduces it, then make it pass"
- "Refactor X" → "Ensure tests pass before and after"

For multi-step tasks, state a brief plan with a verification check per step.

### 5. No AI attribution

Never add AI-tool attribution to commits, PR descriptions, code comments,
docs, or any other artifact. This means **no**:
- "Generated with Claude Code", "Co-authored by Claude", "Made with ChatGPT",
  or any similar phrasing.
- `Co-Authored-By: Claude …`, `Co-Authored-By: ChatGPT …`, or any other
  AI co-author trailer.
- "AI-assisted", "written with the help of an LLM", etc., as comments or
  changelog entries.

Write the message as the human author. Do not mention AI tools used to
produce the work.
